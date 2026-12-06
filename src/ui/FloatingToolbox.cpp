#include "FloatingToolbox.h"

#include "CursorManager.h"

#include <windowsx.h>

#include <d2d1effects.h>
#include <dwrite_3.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <initializer_list>
#include <utility>
#include <vector>

#include "../graphics/GraphicsDevice.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "dwrite.lib")

namespace wind {

namespace {

constexpr wchar_t kWindowClassName[] = L"WindFloatingToolboxClass";
constexpr wchar_t kWindowTitle[] = L"Wind Toolbox";

constexpr UINT_PTR kExitTimerId = 1;
constexpr double kAnimSeconds = 0.185;
constexpr UINT kExitTimerSlackMs = 15;

// Layout constants in DIPs (multiplied by the monitor scale).
//
// Apple HIG continuous-squircle shell: one 16 DIP corner squircle holding two
// rows. Row 1 (44 DIP) carries the 7 tools and 4 global actions as uniform
// 34 x 34 DIP squares inset 5 DIP from the top and sides; Row 2 (42 DIP) holds
// the contextual controls for the active tool as 32 x 32 DIP chips, centred.
// Every control squircle uses the same 8 DIP continuous corner.
constexpr float kShadowPadSideDip = 24.0f;
constexpr float kShadowPadTopDip = 16.0f;
constexpr float kShadowPadBottomDip = 34.0f; // >= 3 * 8.5 + 7 ambient extent
constexpr float kRow1HeightDip = 44.0f;
constexpr float kRow2HeightDip = 42.0f;
constexpr float kBarHeightDip = kRow1HeightDip + kRow2HeightDip;
constexpr float kOuterSquircleRadiusDip = 16.0f;
constexpr float kButtonInsetDip = 5.0f;
constexpr float kButtonSquircleRadiusDip = 8.0f;
constexpr float kChipDip = 32.0f;
constexpr float kTopOffsetDip = 16.0f;
constexpr float kHiddenOffsetDip = -40.0f;
constexpr float kButtonGapDip = 2.0f;
constexpr float kChipGapDip = 2.0f;
constexpr float kReadoutGapDip = 6.0f;
constexpr float kSwatchPitchDip = 24.0f;     // swatch column width (hit height = chip height)
constexpr float kSwatchDiameterDip = 15.0f;
constexpr float kSwatchRingGapDip = 1.75f;
constexpr float kSwatchRingDip = 1.5f;
constexpr float kDividerMarginDip = 8.0f;
constexpr float kRow1DividerHeightDip = 20.0f;
constexpr float kRow2DividerHeightDip = 18.0f;
constexpr float kRowHairlineInsetDip = 12.0f;
constexpr float kIconDip = 17.0f;            // 50% of the 34 DIP control (authored on a 24x24 grid)
constexpr float kChipIconDip = 16.0f;        // 50% of the 32 DIP Row 2 chip
constexpr float kIconGrid = 24.0f;
constexpr float kIconStrokeGrid = 1.55f;     // stroke width in icon-grid units
constexpr float kEraserRingStrokeDip = 1.35f;
constexpr float kReadoutWidthDip = 48.0f;
constexpr float kSelectionReadoutWidthDip = 64.0f; // fits "24 items"

constexpr float kReadoutHeightDip = 24.0f;
constexpr float kReadoutFontDip = 11.5f;

// Row 2 behaviour.
constexpr float kPenWheelStepDip = 0.5f;          // Pen + shapes
constexpr float kWideWheelStepDip = 2.0f;         // Highlighter + Eraser
constexpr float kWheelFastMultiplier = 5.0f;      // with Shift held
constexpr float kOpacityWheelStep = 0.05f;
constexpr float kOpacityMin = 0.15f;
constexpr float kOpacityMax = 0.75f;
constexpr float kOpacityPresets[] = { 0.25f, 0.35f, 0.50f, 0.65f };
constexpr float kRoundedCornerOnDip = 10.0f;
constexpr float kRoundedCornerThresholdDip = 0.5f;

// Layered Apple elevation shadow (baked once per Show()).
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

// Frosted vibrancy backdrop (baked once per Show()). A moderate sigma keeps the
// wallpaper's colour fields recognisable through the glass, as NSVisualEffectView does.
constexpr float kBackdropBlurSigmaDip = 12.0f;
constexpr float kBackdropSaturation = 1.25f; // calm: no milky over-bright wash on light wallpapers

// Frost micro-grain tile: +-1.5% luminance at ~2.2% coverage, dithers the
// glass gradients and gives the surface a physical etched texture.
constexpr UINT kGrainTilePx = 64;
constexpr float kGrainAlpha = 0.022f;
constexpr float kGrainLuminanceSpan = 0.68f; // 0.022 * 0.68 ~= +-1.5% luminance

// Action ids (Row 1, after the tools).
constexpr uint8_t kActionUndo = 0;
constexpr uint8_t kActionRedo = 1;
constexpr uint8_t kActionClear = 2;
constexpr uint8_t kActionSettings = 3;
constexpr uint8_t kActionClose = 4;

// Icon ids (order of FloatingToolbox::icons_). Tool icons follow ToolType.
constexpr size_t kIconPen = 0;
constexpr size_t kIconHighlighter = 1;
constexpr size_t kIconLine = 2;
constexpr size_t kIconArrow = 3;
constexpr size_t kIconRectangle = 4;
constexpr size_t kIconEllipse = 5;
constexpr size_t kIconEraser = 6;
constexpr size_t kIconLasso = 7;
constexpr size_t kIconUndo = 8;
constexpr size_t kIconRedo = 9;
constexpr size_t kIconClear = 10;
constexpr size_t kIconSettings = 11;
constexpr size_t kIconClose = 12;
constexpr size_t kIconSmoothing = 13;
constexpr size_t kIconDashed = 14;
constexpr size_t kIconDoubleArrow = 15;
constexpr size_t kIconFillSquare = 16;
constexpr size_t kIconFillCircle = 17;
constexpr size_t kIconRounded = 18;
constexpr size_t kIconWholeStroke = 19;
constexpr size_t kIconClone = 20;
constexpr size_t kIconCopy = 21;
constexpr size_t kIconPaste = 22;
constexpr size_t kIconTrash = 23;
constexpr size_t kIconSelectAll = 24;
static_assert(kIconPen + static_cast<size_t>(ToolType::Ellipse) == kIconEllipse);
static_assert(kIconPen + static_cast<size_t>(ToolType::Eraser) == kIconEraser);
static_assert(kIconPen + static_cast<size_t>(ToolType::Lasso) == kIconLasso);

// Palette: macOS dark Liquid Glass HUD (translucent graphite + white vibrancy).
constexpr D2D1_COLOR_F kGlassTop{ 0.085f, 0.090f, 0.105f, 0.62f };        // over blurred backdrop
constexpr D2D1_COLOR_F kGlassBottom{ 0.062f, 0.066f, 0.080f, 0.70f };
constexpr float kGlassOpaqueTopAlpha = 0.84f;                              // no backdrop available
constexpr float kGlassOpaqueBottomAlpha = 0.90f;
constexpr D2D1_COLOR_F kKeyline{ 0.0f, 0.0f, 0.0f, 0.14f }; // edge separation on white, not an outline
constexpr D2D1_COLOR_F kDivider{ 1.0f, 1.0f, 1.0f, 0.085f };
constexpr D2D1_COLOR_F kRowHairline{ 1.0f, 1.0f, 1.0f, 0.065f };
constexpr D2D1_COLOR_F kReadoutWell{ 0.0f, 0.0f, 0.0f, 0.20f };       // recessed live readout
constexpr D2D1_COLOR_F kReadoutWellEmphasized{ 1.0f, 1.0f, 1.0f, 0.08f }; // clickable opacity pill
constexpr D2D1_COLOR_F kReadoutEdge{ 1.0f, 1.0f, 1.0f, 0.06f };
constexpr D2D1_COLOR_F kReadoutText{ 1.0f, 1.0f, 1.0f, 0.62f };
constexpr D2D1_COLOR_F kReadoutTextEmphasized{ 1.0f, 1.0f, 1.0f, 0.90f };
constexpr D2D1_COLOR_F kHoverWash{ 1.0f, 1.0f, 1.0f, 0.09f };
constexpr D2D1_COLOR_F kPressedWash{ 1.0f, 1.0f, 1.0f, 0.15f };
constexpr D2D1_COLOR_F kChipFill{ 1.0f, 1.0f, 1.0f, 0.13f };
constexpr D2D1_COLOR_F kChipShadow{ 0.0f, 0.0f, 0.0f, 0.08f };
constexpr D2D1_COLOR_F kIconIdle{ 1.0f, 1.0f, 1.0f, 0.84f };
constexpr D2D1_COLOR_F kIconHover{ 1.0f, 1.0f, 1.0f, 0.96f };
constexpr D2D1_COLOR_F kIconActive{ 1.0f, 1.0f, 1.0f, 1.0f };
constexpr D2D1_COLOR_F kSwatchRing{ 1.0f, 1.0f, 1.0f, 1.0f };
constexpr D2D1_COLOR_F kSwatchRim{ 1.0f, 1.0f, 1.0f, 0.12f };
constexpr D2D1_COLOR_F kSwatchEdge{ 0.0f, 0.0f, 0.0f, 0.24f };
constexpr D2D1_COLOR_F kCloseHoverFill{ 1.0f, 0.27f, 0.23f, 0.28f };   // macOS System Red tint
constexpr D2D1_COLOR_F kClosePressedFill{ 1.0f, 0.27f, 0.23f, 0.40f };
constexpr float kDisabledAlpha = 0.26f;
constexpr float kChipHoverBoost = 0.04f;
constexpr float kChipPressedBoost = 0.07f;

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

bool SameState(const ToolState& a, const ToolState& b) {
    return a.tool == b.tool && a.colorIndex == b.colorIndex && a.size == b.size &&
           a.canUndo == b.canUndo && a.canRedo == b.canRedo && a.canClear == b.canClear &&
           a.configOpen == b.configOpen && a.selectedCount == b.selectedCount &&
           a.hasClipboard == b.hasClipboard;
}

bool SameColor(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) {
    constexpr float kEps = 0.0005f;
    return std::fabs(a.r - b.r) < kEps && std::fabs(a.g - b.g) < kEps && std::fabs(a.b - b.b) < kEps &&
           std::fabs(a.a - b.a) < kEps;
}

bool SameMonitor(const MonitorInfo& a, const MonitorInfo& b) {
    return a.handle == b.handle && a.dpiX == b.dpiX && a.dpiY == b.dpiY &&
           EqualRect(&a.bounds, &b.bounds) != FALSE;
}

bool SameSizes(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    for (size_t i = 0; i < a.size(); ++i) {
        if (!FloatNearlyEqual(a[i], b[i])) {
            return false;
        }
    }
    return true;
}

// Only the fields the bar actually displays; hotkeys, sensitivity, glow etc.
// may change without costing a present.
bool SameVisualConfig(const AppConfig& a, const AppConfig& b) {
    for (size_t i = 0; i < kColorPaletteCount; ++i) {
        if (!SameColor(a.palette[i], b.palette[i])) {
            return false;
        }
    }
    return a.smoothingEnabled == b.smoothingEnabled &&
           a.eraserWholeStroke == b.eraserWholeStroke &&
           FloatNearlyEqual(a.highlighterOpacity, b.highlighterOpacity) &&
           SameSizes(a.penSizesDip, b.penSizesDip) &&
           SameSizes(a.highlighterSizesDip, b.highlighterSizesDip) &&
           SameSizes(a.eraserSizesDip, b.eraserSizesDip) &&
           a.shapeFilled == b.shapeFilled && a.shapeDashed == b.shapeDashed &&
           (a.rectCornerRadiusDip > kRoundedCornerThresholdDip) ==
               (b.rectCornerRadiusDip > kRoundedCornerThresholdDip) &&
           a.arrowDoubleHeaded == b.arrowDoubleHeaded;
}

size_t SizeSlot(BrushSize size) {
    return static_cast<size_t>(std::clamp(static_cast<int>(size), 0, 2));
}

// The preset array a tool's S / M / L sizes live in (shapes share the pen's).
std::array<float, 3>& SizesForTool(AppConfig& config, ToolType tool) {
    switch (tool) {
    case ToolType::Highlighter:
        return config.highlighterSizesDip;
    case ToolType::Eraser:
        return config.eraserSizesDip;
    default:
        return config.penSizesDip;
    }
}

const std::array<float, 3>& SizesForTool(const AppConfig& config, ToolType tool) {
    return SizesForTool(const_cast<AppConfig&>(config), tool);
}

// Live glyph diameter (DIP) for a size preset, so scroll-wheel tweaks are
// visible in the dot itself, not only in the readout.
float SizeGlyphDip(ToolType tool, float sizeDip) {
    switch (tool) {
    case ToolType::Highlighter:
        return std::clamp(sizeDip * 0.30f, 4.0f, 16.0f);
    case ToolType::Eraser:
        return std::clamp(4.0f + sizeDip * 0.22f, 8.0f, 22.0f);
    default:
        return std::clamp(1.5f + sizeDip * 0.80f, 3.0f, 16.0f);
    }
}

void FormatSizeText(float sizeDip, wchar_t* buffer, size_t count) {
    const float rounded = std::round(sizeDip);
    if (std::fabs(sizeDip - rounded) < 0.05f) {
        swprintf_s(buffer, count, L"%.0f px", rounded);
    } else {
        swprintf_s(buffer, count, L"%.1f px", sizeDip);
    }
}

void FormatSelectionText(size_t selected, wchar_t* buffer, size_t count) {
    if (selected == 0) {
        swprintf_s(buffer, count, L"None");
    } else {
        swprintf_s(buffer, count, selected == 1 ? L"%zu item" : L"%zu items", selected);
    }
}

void FormatOpacityText(float opacity, wchar_t* buffer, size_t count) {
    swprintf_s(buffer, count, L"%d%%", static_cast<int>(std::lround(opacity * 100.0f)));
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

// Builds an Apple G2 continuous-curvature squircle (superellipse-matched cubic
// Bezier corners) for `rect` with nominal corner `radius`. The curve leaves the
// flat edge 1.40 * r from the vertex, so curvature ramps up gradually instead
// of jumping like a circular arc.
ComPtr<ID2D1PathGeometry> BuildSquircleGeometry(ID2D1Factory* factory, const D2D1_RECT_F& rect, float radius) {
    if (!factory) {
        return nullptr;
    }
    const float w = rect.right - rect.left;
    const float h = rect.bottom - rect.top;
    if (w <= 0.0f || h <= 0.0f) {
        return nullptr;
    }

    // Continuous squircle lead-in reaches 1.40*r along each edge (clamped to half-side).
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

    // Symmetric two-cubic continuous corner: zero-curvature lead-in along the flat
    // edge (c1 = 0.56*p), smooth 45-deg shoulder midpoint (m = 0.19*p, c2 = 0.155*p).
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
    // Top edge -> Top-Right corner
    sink->AddLine(Pt(R - p, T));
    addCorner(Pt(R, T), Pt(-1.0f, 0.0f), Pt(0.0f, 1.0f));
    // Right edge -> Bottom-Right corner
    sink->AddLine(Pt(R, B - p));
    addCorner(Pt(R, B), Pt(0.0f, -1.0f), Pt(-1.0f, 0.0f));
    // Bottom edge -> Bottom-Left corner
    sink->AddLine(Pt(L + p, B));
    addCorner(Pt(L, B), Pt(1.0f, 0.0f), Pt(0.0f, -1.0f));
    // Left edge -> Top-Left corner
    sink->AddLine(Pt(L, T + p));
    addCorner(Pt(L, T), Pt(0.0f, 1.0f), Pt(1.0f, 0.0f));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);

    if (FAILED(sink->Close())) {
        return nullptr;
    }
    return path;
}

// Small premultiplied 96-DPI bitmap usable both as a render target and as a
// draw source (for activation-scoped baked layers).
bool CreateTargetBitmap(ID2D1DeviceContext* context, UINT width, UINT height, ComPtr<ID2D1Bitmap1>& out) {
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    const HRESULT hr = context->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0, &props, &out);
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: CreateBitmap (baked layer)", hr);
        out.Reset();
        return false;
    }
    return true;
}

// --- Icon path construction (24x24 grid) ------------------------------------

template <typename Fn>
ComPtr<ID2D1Geometry> BuildPath(ID2D1Factory* factory, Fn&& build) {
    ComPtr<ID2D1PathGeometry> path;
    HRESULT hr = factory->CreatePathGeometry(&path);
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: CreatePathGeometry", hr);
        return nullptr;
    }
    ComPtr<ID2D1GeometrySink> sink;
    hr = path->Open(&sink);
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: ID2D1PathGeometry::Open", hr);
        return nullptr;
    }
    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    build(sink.Get());
    hr = sink->Close();
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: ID2D1GeometrySink::Close", hr);
        return nullptr;
    }
    ComPtr<ID2D1Geometry> geometry;
    path.As(&geometry);
    return geometry;
}

void AddPolyline(ID2D1GeometrySink* sink, std::initializer_list<D2D1_POINT_2F> points, bool closed) {
    if (points.size() < 2) {
        return;
    }
    auto it = points.begin();
    sink->BeginFigure(*it, closed ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
    for (++it; it != points.end(); ++it) {
        sink->AddLine(*it);
    }
    sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
}

// Closed circle figure built from two half arcs.
void AddCircle(ID2D1GeometrySink* sink, D2D1_POINT_2F c, float r) {
    sink->BeginFigure(Pt(c.x + r, c.y), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddArc(D2D1::ArcSegment(Pt(c.x - r, c.y), D2D1::SizeF(r, r), 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->AddArc(D2D1::ArcSegment(Pt(c.x + r, c.y), D2D1::SizeF(r, r), 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
}

// Point in a rotated frame: origin + u * t + n * s, with u pointing up-right
// (45 degrees) and n perpendicular to it (down-right).
struct DiagonalFrame {
    D2D1_POINT_2F origin;
    D2D1_POINT_2F operator()(float t, float s) const {
        constexpr float k = 0.70710678f;
        return Pt(origin.x + k * t + k * s, origin.y - k * t + k * s);
    }
};

} // namespace

// ============================================================================
// Lifetime
// ============================================================================

FloatingToolbox::~FloatingToolbox() {
    Shutdown();
}

bool FloatingToolbox::Initialize(HINSTANCE hInstance, GraphicsDevice* graphics, ToolboxCallbacks callbacks) {
    if (!graphics) {
        DebugLog(L"FloatingToolbox: Initialize requires a non-null GraphicsDevice.");
        return false;
    }

    hInstance_ = hInstance;
    graphics_ = graphics;
    callbacks_ = std::move(callbacks);

    // DirectWrite renders only the tiny Row 2 readouts; without it the bar
    // still works (the pills just stay blank), so failure is not fatal.
    if (!dwriteFactory_) {
        const HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                               reinterpret_cast<IUnknown**>(dwriteFactory_.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            DebugLogHr(L"FloatingToolbox: DWriteCreateFactory", hr);
            dwriteFactory_.Reset();
        }
    }
    if (dwriteFactory_ && !tabularTypography_ && SUCCEEDED(dwriteFactory_->CreateTypography(&tabularTypography_))) {
        const DWRITE_FONT_FEATURE tabular{ DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1 };
        tabularTypography_->AddFontFeature(tabular);
    }

    if (graphics_->GetD2DFactory()) {
        CreateIconGeometries();
    }
    return EnsureWindow();
}

void FloatingToolbox::Shutdown() {
    HideImmediate();

    if (hwnd_) {
        DestroyWindow(hwnd_); // WM_NCDESTROY clears hwnd_.
        hwnd_ = nullptr;
    }
    if (classRegistered_) {
        UnregisterClassW(kWindowClassName, hInstance_);
        classRegistered_ = false;
    }

    for (auto& icon : icons_) {
        icon = IconGeometry{};
    }
    strokeStyle_.Reset();
    iconFactory_.Reset();
    readoutFormat_.Reset();
    tabularTypography_.Reset();
    dwriteFactory_.Reset();
    callbacks_ = ToolboxCallbacks{};
    graphics_ = nullptr;
    hInstance_ = nullptr;
}

bool FloatingToolbox::EnsureWindow() {
    if (hwnd_ && IsWindow(hwnd_)) {
        return true;
    }
    hwnd_ = nullptr;

    if (!classRegistered_) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = 0; // no CS_DBLCLKS: a fast second click is just another click
        wc.lpfnWndProc = &FloatingToolbox::WndProc;
        wc.hInstance = hInstance_;
        wc.hCursor = nullptr; // WM_SETCURSOR owns cursor selection via live hit-test
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kWindowClassName;

        if (RegisterClassExW(&wc)) {
            classRegistered_ = true;
        } else if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            DebugLogHr(L"FloatingToolbox: RegisterClassExW", HRESULT_FROM_WIN32(GetLastError()));
            return false;
        }
    }

    const HWND hwnd = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP,
        kWindowClassName, kWindowTitle, WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, hInstance_, this);
    if (!hwnd) {
        DebugLogHr(L"FloatingToolbox: CreateWindowExW", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    hwnd_ = hwnd;
    CursorManager::DisableWindowsInkFeedback(hwnd_);

    // Before the window is ever shown: OBS Display Capture and Window Capture
    // both omit this window, while it stays visible on the physical monitor.
    captureAffinity_.Apply(hwnd_, config_.showUiInCapture, L"FloatingToolbox");
    return true;
}

bool FloatingToolbox::CreateIconGeometries() {
    ID2D1Factory1* factory = graphics_ ? graphics_->GetD2DFactory() : nullptr;
    if (!factory) {
        return false;
    }
    if (iconFactory_.Get() == factory && strokeStyle_) {
        return true;
    }

    // Factory changed (e.g. after RecoverFromDeviceLost): rebuild all geometries.
    for (auto& icon : icons_) {
        icon = IconGeometry{};
    }
    strokeStyle_.Reset();
    iconFactory_.Reset();

    const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_SOLID, 0.0f);
    if (const HRESULT styleHr = factory->CreateStrokeStyle(props, nullptr, 0, &strokeStyle_);
        FAILED(styleHr)) {
        DebugLogHr(L"FloatingToolbox: CreateStrokeStyle", styleHr);
        return false;
    }

    // Icons are authored on a 24x24 grid with 1.55-unit round-cap strokes, after
    // the matching SF Symbols. Only the ink accents (pen nib, highlighter
    // underline) are tinted; everything else stays monochrome white/silver.

    // Pen (pencil.tip): slim angled pencil, ferrule band, rounded cap. The
    // graphite tip is a solid accent drawn over the outline in the ink color.
    {
        const DiagonalFrame p{ Pt(3.8f, 20.2f) };
        constexpr float w = 2.5f;
        constexpr float cone = 4.8f;
        constexpr float tip = 2.4f;
        constexpr float tipW = w * tip / cone;
        icons_[kIconPen].stroke = BuildPath(factory, [&](ID2D1GeometrySink* sink) {
            sink->BeginFigure(p(0.0f, 0.0f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(p(cone, w));
            sink->AddLine(p(17.2f, w));
            sink->AddArc(D2D1::ArcSegment(p(17.2f, -w), D2D1::SizeF(w, w), 0.0f,
                                          D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->AddLine(p(cone, -w));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            AddPolyline(sink, { p(cone, w), p(cone, -w) }, false);
            AddPolyline(sink, { p(14.0f, w), p(14.0f, -w) }, false);
        });
        icons_[kIconPen].fill = BuildPath(factory, [&](ID2D1GeometrySink* sink) {
            AddPolyline(sink, { p(0.0f, 0.0f), p(cone, w), p(cone, -w) }, true);
        });
        icons_[kIconPen].fillAlpha = 0.22f;
        icons_[kIconPen].accent = BuildPath(factory, [&](ID2D1GeometrySink* sink) {
            AddPolyline(sink, { p(0.0f, 0.0f), p(tip, tipW), p(tip, -tipW) }, true);
        });
        icons_[kIconPen].accentWidth = kIconStrokeGrid;
        icons_[kIconPen].accentFilled = true;
    }

    // Highlighter (highlighter): chisel-tip marker; the underline is the ink swatch.
    {
        const DiagonalFrame p{ Pt(6.2f, 15.6f) };
        icons_[kIconHighlighter].stroke = BuildPath(factory, [&](ID2D1GeometrySink* sink) {
            AddPolyline(sink, { p(0.0f, -1.8f), p(1.6f, 1.9f), p(4.2f, 3.0f), p(4.2f, -3.0f) }, true);
            AddPolyline(sink, { p(5.4f, -3.5f), p(5.4f, 3.5f), p(15.2f, 3.5f), p(15.2f, -3.5f) }, true);
        });
        icons_[kIconHighlighter].fill = BuildPath(factory, [&](ID2D1GeometrySink* sink) {
            AddPolyline(sink, { p(0.0f, -1.8f), p(1.6f, 1.9f), p(4.2f, 3.0f), p(4.2f, -3.0f) }, true);
        });
        icons_[kIconHighlighter].fillAlpha = 0.40f;
        icons_[kIconHighlighter].accent = BuildPath(factory, [](ID2D1GeometrySink* sink) {
            AddPolyline(sink, { Pt(3.6f, 21.0f), Pt(13.0f, 21.0f) }, false);
        });
        icons_[kIconHighlighter].accentWidth = 2.5f;
    }

    // Line (line.diagonal).
    icons_[kIconLine].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(5.0f, 19.0f), Pt(19.0f, 5.0f) }, false);
    });

    // Arrow (arrow.up.right): diagonal shaft with an open chevron head.
    icons_[kIconArrow].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(5.5f, 18.5f), Pt(18.0f, 6.0f) }, false);
        AddPolyline(sink, { Pt(8.5f, 5.5f), Pt(18.5f, 5.5f), Pt(18.5f, 15.5f) }, false);
    });

    // Rectangle (rectangle): plain rounded outline.
    {
        ComPtr<ID2D1RoundedRectangleGeometry> rounded;
        const HRESULT hr = factory->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(D2D1::RectF(3.5f, 6.0f, 20.5f, 18.0f), 3.0f, 3.0f), &rounded);
        if (FAILED(hr)) {
            DebugLogHr(L"FloatingToolbox: CreateRoundedRectangleGeometry", hr);
            return false;
        }
        rounded.As(&icons_[kIconRectangle].stroke);
    }

    // Ellipse (circle): centered r = 7.2 ring, same optical weight as Rectangle.
    icons_[kIconEllipse].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddCircle(sink, Pt(12.0f, 12.0f), 7.2f);
    });

    // Eraser (eraser): tilted block with a shaded rubber end and a ground line.
    {
        const DiagonalFrame q{ Pt(12.4f, 10.6f) };
        constexpr float len = 7.4f;
        constexpr float w = 4.6f;
        icons_[kIconEraser].stroke = BuildPath(factory, [&](ID2D1GeometrySink* sink) {
            AddPolyline(sink, { q(-len, -w), q(-len, w), q(len, w), q(len, -w) }, true);
            AddPolyline(sink, { q(-1.6f, -w), q(-1.6f, w) }, false);
            AddPolyline(sink, { Pt(11.8f, 21.2f), Pt(20.4f, 21.2f) }, false);
        });
        icons_[kIconEraser].fill = BuildPath(factory, [&](ID2D1GeometrySink* sink) {
            AddPolyline(sink, { q(-len, -w), q(-len, w), q(-1.6f, w), q(-1.6f, -w) }, true);
        });
        icons_[kIconEraser].fillAlpha = 0.38f;
    }

    // Lasso (lasso): an open freehand loop whose tail drops from a small knot.
    {
        const auto loop = [](ID2D1GeometrySink* sink, D2D1_FIGURE_BEGIN begin) {
            sink->BeginFigure(Pt(8.6f, 15.0f), begin);
            sink->AddBezier(D2D1::BezierSegment(Pt(4.6f, 13.6f), Pt(3.0f, 10.4f), Pt(4.8f, 7.6f)));
            sink->AddBezier(D2D1::BezierSegment(Pt(7.0f, 4.2f), Pt(14.2f, 3.0f), Pt(18.4f, 5.4f)));
            sink->AddBezier(D2D1::BezierSegment(Pt(21.8f, 7.4f), Pt(21.2f, 11.8f), Pt(17.2f, 13.8f)));
            sink->AddBezier(D2D1::BezierSegment(Pt(14.6f, 15.1f), Pt(11.4f, 15.5f), Pt(8.6f, 15.0f)));
        };
        icons_[kIconLasso].stroke = BuildPath(factory, [&](ID2D1GeometrySink* sink) {
            loop(sink, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->BeginFigure(Pt(8.6f, 15.0f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddBezier(D2D1::BezierSegment(Pt(7.6f, 16.8f), Pt(8.8f, 18.6f), Pt(7.2f, 20.8f)));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            AddCircle(sink, Pt(9.2f, 15.4f), 1.3f);
        });
        icons_[kIconLasso].fill = BuildPath(factory, [&](ID2D1GeometrySink* sink) {
            loop(sink, D2D1_FIGURE_BEGIN_FILLED);
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        });
        icons_[kIconLasso].fillAlpha = 0.16f;
    }

    // Undo (arrow.uturn.backward): chevron + U-turn return path.
    icons_[kIconUndo].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(8.8f, 13.6f), Pt(4.2f, 9.0f), Pt(8.8f, 4.4f) }, false);
        sink->BeginFigure(Pt(4.2f, 9.0f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(Pt(14.5f, 9.0f));
        sink->AddArc(D2D1::ArcSegment(Pt(20.0f, 14.5f), D2D1::SizeF(5.5f, 5.5f), 0.0f,
                                      D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddArc(D2D1::ArcSegment(Pt(14.5f, 20.0f), D2D1::SizeF(5.5f, 5.5f), 0.0f,
                                      D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(Pt(11.0f, 20.0f));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
    });

    // Redo (arrow.uturn.forward): exact horizontal mirror of Undo.
    icons_[kIconRedo].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(15.2f, 13.6f), Pt(19.8f, 9.0f), Pt(15.2f, 4.4f) }, false);
        sink->BeginFigure(Pt(19.8f, 9.0f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(Pt(9.5f, 9.0f));
        sink->AddArc(D2D1::ArcSegment(Pt(4.0f, 14.5f), D2D1::SizeF(5.5f, 5.5f), 0.0f,
                                      D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddArc(D2D1::ArcSegment(Pt(9.5f, 20.0f), D2D1::SizeF(5.5f, 5.5f), 0.0f,
                                      D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(Pt(13.0f, 20.0f));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
    });

    // Clear all (trash).
    icons_[kIconClear].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(3.5f, 6.0f), Pt(20.5f, 6.0f) }, false);

        sink->BeginFigure(Pt(5.5f, 6.0f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(Pt(6.3f, 19.8f));
        sink->AddArc(D2D1::ArcSegment(Pt(8.3f, 21.6f), D2D1::SizeF(2.0f, 2.0f), 0.0f,
                                      D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(Pt(15.7f, 21.6f));
        sink->AddArc(D2D1::ArcSegment(Pt(17.7f, 19.8f), D2D1::SizeF(2.0f, 2.0f), 0.0f,
                                      D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(Pt(18.5f, 6.0f));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);

        sink->BeginFigure(Pt(8.5f, 6.0f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(Pt(8.5f, 4.4f));
        sink->AddArc(D2D1::ArcSegment(Pt(10.3f, 2.6f), D2D1::SizeF(1.8f, 1.8f), 0.0f,
                                      D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(Pt(13.7f, 2.6f));
        sink->AddArc(D2D1::ArcSegment(Pt(15.5f, 4.4f), D2D1::SizeF(1.8f, 1.8f), 0.0f,
                                      D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(Pt(15.5f, 6.0f));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);

        AddPolyline(sink, { Pt(10.2f, 10.5f), Pt(10.2f, 17.2f) }, false);
        AddPolyline(sink, { Pt(13.8f, 10.5f), Pt(13.8f, 17.2f) }, false);
    });

    // Settings (slider.horizontal.3): three tracks with staggered open knobs
    // (right, left, centre). Each track breaks at its knob, so the ring reads
    // as a clean hollow thumb; a faint tint fills the thumbs like glass beads.
    {
        constexpr float kTrackLeft = 3.5f;
        constexpr float kTrackRight = 20.5f;
        constexpr float kKnobR = 2.3f;
        constexpr D2D1_POINT_2F kKnobs[3] = { { 15.5f, 6.0f }, { 8.5f, 12.0f }, { 13.0f, 18.0f } };
        icons_[kIconSettings].stroke = BuildPath(factory, [&](ID2D1GeometrySink* sink) {
            for (const D2D1_POINT_2F& k : kKnobs) {
                AddPolyline(sink, { Pt(kTrackLeft, k.y), Pt(k.x - kKnobR, k.y) }, false);
                AddPolyline(sink, { Pt(k.x + kKnobR, k.y), Pt(kTrackRight, k.y) }, false);
                AddCircle(sink, k, kKnobR);
            }
        });
        icons_[kIconSettings].fill = BuildPath(factory, [&](ID2D1GeometrySink* sink) {
            for (const D2D1_POINT_2F& k : kKnobs) {
                AddCircle(sink, k, kKnobR);
            }
        });
        icons_[kIconSettings].fillAlpha = 0.30f;
    }

    // Close (xmark): same optical weight as its Undo / Clear neighbours.
    icons_[kIconClose].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(6.6f, 6.6f), Pt(17.4f, 17.4f) }, false);
        AddPolyline(sink, { Pt(17.4f, 6.6f), Pt(6.6f, 17.4f) }, false);
    });

    // --- Row 2 contextual toggles (drawn at 16 DIP in 32 DIP chips). --------

    // Smoothing (scribble.variable): one soft S-curve, both lobes the same
    // radius, so it reads as a stabilised stroke rather than a letter.
    icons_[kIconSmoothing].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        sink->BeginFigure(Pt(3.5f, 16.5f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddBezier(D2D1::BezierSegment(Pt(5.5f, 4.5f), Pt(10.5f, 4.5f), Pt(12.0f, 12.0f)));
        sink->AddBezier(D2D1::BezierSegment(Pt(13.5f, 19.5f), Pt(18.5f, 19.5f), Pt(20.5f, 7.5f)));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
    });

    // Dashed (line.diagonal, dashed): three round-capped dashes on the Line diagonal.
    icons_[kIconDashed].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        const auto along = [](float t) { return Pt(5.0f + 14.0f * t, 19.0f - 14.0f * t); };
        AddPolyline(sink, { along(0.00f), along(0.22f) }, false);
        AddPolyline(sink, { along(0.39f), along(0.61f) }, false);
        AddPolyline(sink, { along(0.78f), along(1.00f) }, false);
    });

    // Double-headed arrow (arrow.left.and.right).
    icons_[kIconDoubleArrow].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(4.0f, 12.0f), Pt(20.0f, 12.0f) }, false);
        AddPolyline(sink, { Pt(8.2f, 7.8f), Pt(4.0f, 12.0f), Pt(8.2f, 16.2f) }, false);
        AddPolyline(sink, { Pt(15.8f, 7.8f), Pt(20.0f, 12.0f), Pt(15.8f, 16.2f) }, false);
    });

    // Fill (square.fill / circle.fill): outline plus an inset well that the
    // renderer floods with the ink colour while the toggle is on.
    {
        ComPtr<ID2D1RoundedRectangleGeometry> outline;
        ComPtr<ID2D1RoundedRectangleGeometry> well;
        HRESULT hr = factory->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(D2D1::RectF(4.5f, 5.5f, 19.5f, 18.5f), 3.0f, 3.0f), &outline);
        if (SUCCEEDED(hr)) {
            hr = factory->CreateRoundedRectangleGeometry(
                D2D1::RoundedRect(D2D1::RectF(7.0f, 8.0f, 17.0f, 16.0f), 1.4f, 1.4f), &well);
        }
        if (FAILED(hr)) {
            DebugLogHr(L"FloatingToolbox: CreateRoundedRectangleGeometry (fill)", hr);
            return false;
        }
        outline.As(&icons_[kIconFillSquare].stroke);
        well.As(&icons_[kIconFillSquare].accent);
        icons_[kIconFillSquare].accentFilled = true;
    }
    icons_[kIconFillCircle].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddCircle(sink, Pt(12.0f, 12.0f), 7.4f);
    });
    icons_[kIconFillCircle].accent = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddCircle(sink, Pt(12.0f, 12.0f), 4.6f);
    });
    icons_[kIconFillCircle].accentFilled = true;

    // Rounded corners (corner radius): one corner sweeping from the left edge
    // into the top edge, its interior lightly tinted like glass.
    icons_[kIconRounded].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        sink->BeginFigure(Pt(5.0f, 20.0f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(Pt(5.0f, 13.0f));
        sink->AddArc(D2D1::ArcSegment(Pt(13.0f, 5.0f), D2D1::SizeF(8.0f, 8.0f), 0.0f,
                                      D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(Pt(20.0f, 5.0f));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
    });
    icons_[kIconRounded].fill = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        sink->BeginFigure(Pt(5.0f, 20.0f), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(Pt(5.0f, 13.0f));
        sink->AddArc(D2D1::ArcSegment(Pt(13.0f, 5.0f), D2D1::SizeF(8.0f, 8.0f), 0.0f,
                                      D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(Pt(20.0f, 5.0f));
        sink->AddLine(Pt(20.0f, 20.0f));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    });
    icons_[kIconRounded].fillAlpha = 0.16f;

    // Whole-stroke eraser: a trace curve paired with a crisp x accent badge.
    icons_[kIconWholeStroke].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        sink->BeginFigure(Pt(3.5f, 18.5f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddBezier(D2D1::BezierSegment(Pt(5.5f, 10.0f), Pt(10.0f, 10.0f), Pt(12.2f, 14.2f)));
        sink->AddBezier(D2D1::BezierSegment(Pt(14.0f, 17.6f), Pt(17.5f, 17.6f), Pt(19.8f, 13.8f)));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
    });
    icons_[kIconWholeStroke].accent = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(14.6f, 4.4f), Pt(20.0f, 9.8f) }, false);
        AddPolyline(sink, { Pt(20.0f, 4.4f), Pt(14.6f, 9.8f) }, false);
    });
    icons_[kIconWholeStroke].accentWidth = kIconStrokeGrid;

    // --- Lasso Row 2 actions. -----------------------------------------------

    // Clone (plus.square.on.square): the copy in front carries a plus.
    icons_[kIconClone].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(8.5f, 7.6f), Pt(8.5f, 3.5f), Pt(20.5f, 3.5f), Pt(20.5f, 15.5f), Pt(16.4f, 15.5f) },
                    false);
        AddPolyline(sink, { Pt(3.5f, 8.5f), Pt(15.5f, 8.5f), Pt(15.5f, 20.5f), Pt(3.5f, 20.5f) }, true);
        AddPolyline(sink, { Pt(9.5f, 11.6f), Pt(9.5f, 17.4f) }, false);
        AddPolyline(sink, { Pt(6.6f, 14.5f), Pt(12.4f, 14.5f) }, false);
    });

    // Copy (doc.on.doc): two stacked pages, the front one lightly frosted.
    icons_[kIconCopy].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(9.0f, 7.4f), Pt(9.0f, 3.5f), Pt(19.5f, 3.5f), Pt(19.5f, 16.0f), Pt(15.6f, 16.0f) },
                    false);
        AddPolyline(sink, { Pt(4.5f, 8.0f), Pt(15.0f, 8.0f), Pt(15.0f, 20.5f), Pt(4.5f, 20.5f) }, true);
        AddPolyline(sink, { Pt(7.4f, 12.4f), Pt(12.1f, 12.4f) }, false);
        AddPolyline(sink, { Pt(7.4f, 16.0f), Pt(12.1f, 16.0f) }, false);
    });
    icons_[kIconCopy].fill = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(4.5f, 8.0f), Pt(15.0f, 8.0f), Pt(15.0f, 20.5f), Pt(4.5f, 20.5f) }, true);
    });
    icons_[kIconCopy].fillAlpha = 0.18f;

    // Paste (doc.on.clipboard): clipboard board with a solid clip tab.
    {
        ComPtr<ID2D1RoundedRectangleGeometry> board;
        ComPtr<ID2D1RoundedRectangleGeometry> clip;
        HRESULT hr = factory->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(D2D1::RectF(5.0f, 5.0f, 19.0f, 21.0f), 2.5f, 2.5f), &board);
        if (SUCCEEDED(hr)) {
            hr = factory->CreateRoundedRectangleGeometry(
                D2D1::RoundedRect(D2D1::RectF(9.0f, 3.0f, 15.0f, 6.6f), 1.2f, 1.2f), &clip);
        }
        if (FAILED(hr)) {
            DebugLogHr(L"FloatingToolbox: CreateRoundedRectangleGeometry (paste)", hr);
            return false;
        }
        board.As(&icons_[kIconPaste].stroke);
        clip.As(&icons_[kIconPaste].fill);
        icons_[kIconPaste].fillAlpha = 1.0f;
    }

    // Delete (trash): lid with handle over a tapered can.
    icons_[kIconTrash].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(4.0f, 6.5f), Pt(20.0f, 6.5f) }, false);
        AddPolyline(sink, { Pt(9.5f, 6.5f), Pt(9.5f, 3.8f), Pt(14.5f, 3.8f), Pt(14.5f, 6.5f) }, false);
        AddPolyline(sink, { Pt(6.0f, 6.5f), Pt(7.2f, 20.4f), Pt(16.8f, 20.4f), Pt(18.0f, 6.5f) }, false);
        AddPolyline(sink, { Pt(10.2f, 10.2f), Pt(10.4f, 16.6f) }, false);
        AddPolyline(sink, { Pt(13.8f, 10.2f), Pt(13.6f, 16.6f) }, false);
    });

    // Select All (rectangle.dashed): a dashed marquee around a frosted fill.
    icons_[kIconSelectAll].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        constexpr float lo = 4.0f;
        constexpr float hi = 20.0f;
        // Corner brackets plus one dash centred on each edge.
        AddPolyline(sink, { Pt(lo, lo + 3.6f), Pt(lo, lo), Pt(lo + 3.6f, lo) }, false);
        AddPolyline(sink, { Pt(hi - 3.6f, lo), Pt(hi, lo), Pt(hi, lo + 3.6f) }, false);
        AddPolyline(sink, { Pt(hi, hi - 3.6f), Pt(hi, hi), Pt(hi - 3.6f, hi) }, false);
        AddPolyline(sink, { Pt(lo + 3.6f, hi), Pt(lo, hi), Pt(lo, hi - 3.6f) }, false);
        AddPolyline(sink, { Pt(10.4f, lo), Pt(13.6f, lo) }, false);
        AddPolyline(sink, { Pt(10.4f, hi), Pt(13.6f, hi) }, false);
        AddPolyline(sink, { Pt(lo, 10.4f), Pt(lo, 13.6f) }, false);
        AddPolyline(sink, { Pt(hi, 10.4f), Pt(hi, 13.6f) }, false);
    });
    icons_[kIconSelectAll].fill = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(7.5f, 7.5f), Pt(16.5f, 7.5f), Pt(16.5f, 16.5f), Pt(7.5f, 16.5f) }, true);
    });
    icons_[kIconSelectAll].fillAlpha = 0.45f;

    for (const auto& icon : icons_) {
        if (!icon.stroke) {
            DebugLog(L"FloatingToolbox: failed to build icon geometry.");
            return false;
        }
    }
    iconFactory_ = factory;
    return true;
}

// ============================================================================
// Show / Dismiss / Hide
// ============================================================================

bool FloatingToolbox::Show(const MonitorInfo& monitor, const ToolState& state, ID2D1Bitmap1* backdropBitmap) {
    if (!graphics_ || !graphics_->IsInitialized()) {
        DebugLog(L"FloatingToolbox: Show without an initialized GraphicsDevice.");
        return false;
    }
    if (!monitor.IsValid()) {
        DebugLog(L"FloatingToolbox: Show with an invalid monitor.");
        return false;
    }
    if (!EnsureWindow() || !CreateIconGeometries()) {
        return false;
    }

    // Already on this monitor: refresh state, and if an exit animation is in
    // flight, cancel it and glide back in from wherever the pill currently is.
    if (visible_ && surface_ && SameMonitor(monitor, monitor_)) {
        if (dismissing_) {
            KillTimer(hwnd_, kExitTimerId);
            dismissing_ = false;
            CursorManager::SetWindowClickThrough(hwnd_, false);
            if (!StartMotion(visualRestY_, 1.0f, true, true)) {
                HideImmediate();
                return false;
            }
        }
        // A fresh frozen frame re-bakes the vibrancy sample; one present covers
        // both the new backdrop and any state change.
        const bool rebaked = backdropBitmap && BakeBackdrop(backdropBitmap);
        if (rebaked && SameState(state, state_)) {
            Render();
        } else {
            UpdateState(state);
        }
        return true;
    }

    // Different monitor (or stale resources): start from scratch.
    HideImmediate();

    monitor_ = monitor;
    state_ = state;
    hoveredIndex_ = -1;
    pressedIndex_ = -1;
    wheelAccum_ = 0;
    presentCount_ = 0;
    ComputeLayout(monitor);

    const int x = monitor.bounds.left + (monitor.Width() - windowWidth_) / 2;
    const int y = monitor.bounds.top;
    SetWindowPos(hwnd_, HWND_TOPMOST, x, y, windowWidth_, windowHeight_, SWP_NOACTIVATE);

    // Bake the activation-scoped glass (shadow + frosted backdrop; both are
    // optional and fall back gracefully), present the single initial frame,
    // then commit the tree with the entrance animation (it starts at opacity 0,
    // so revealing the window cannot flash).
    if (!AllocateResources()) {
        ReleaseResources();
        graphics_->TrimMemory();
        return false;
    }
    if (backdropBitmap) {
        BakeBackdrop(backdropBitmap);
    }
    if (!Render(false) || !StartMotion(visualRestY_, 1.0f, true, false)) {
        ReleaseResources();
        graphics_->TrimMemory();
        return false;
    }

    visible_ = true;
    dismissing_ = false;
    CursorManager::SetWindowClickThrough(hwnd_, false);
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (const auto cb = callbacks_.onCursorRefresh) {
        cb();
    }
    return true;
}

void FloatingToolbox::Dismiss() {
    if (!visible_ || dismissing_) {
        return;
    }
    if (!hwnd_ || !surface_) {
        HideImmediate();
        return;
    }

    if (GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    dismissing_ = true;
    CursorManager::SetWindowClickThrough(hwnd_, true);
    SetInteraction(-1, -1);

    if (!StartMotion(visualHiddenY_, 0.0f, false, true)) {
        HideImmediate();
        return;
    }

    const UINT delayMs = static_cast<UINT>(std::ceil(motion_.duration * 1000.0)) + kExitTimerSlackMs;
    if (SetTimer(hwnd_, kExitTimerId, delayMs, nullptr) == 0) {
        HideImmediate();
        return;
    }
    if (const auto cb = callbacks_.onCursorRefresh) {
        cb();
    }
}

void FloatingToolbox::HideImmediate() {
    const bool wasVisible = visible_;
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
    hoveredIndex_ = -1;
    pressedIndex_ = -1;
    motion_ = Motion{};
    if (wasVisible) {
        if (const auto cb = callbacks_.onCursorRefresh) {
            cb();
        }
    }
}

void FloatingToolbox::FinishDismiss() {
    if (dismissing_) {
        HideImmediate();
    }
}

void FloatingToolbox::UpdateState(const ToolState& state) {
    if (SameState(state, state_)) {
        return;
    }
    const bool toolChanged = state.tool != state_.tool;
    state_ = state;

    if (toolChanged && pillWidth_ > 0.0f) {
        // Row 2 swaps its contextual controls; the shell width never changes.
        LayoutRow2();
        wheelAccum_ = 0;
        if (pressedIndex_ >= static_cast<int>(kRow1Count)) {
            pressedIndex_ = -1;
        }
        RefreshHoverFromCursor();
    }
    if (hoveredIndex_ >= 0 && !IsControlInteractive(static_cast<size_t>(hoveredIndex_))) {
        hoveredIndex_ = -1;
    }
    if (pressedIndex_ >= 0 && !IsControlInteractive(static_cast<size_t>(pressedIndex_))) {
        pressedIndex_ = -1;
    }
    if (visible_ && surface_) {
        Render();
    }
}

void FloatingToolbox::UpdatePalette(const std::array<D2D1_COLOR_F, kColorPaletteCount>& palette) {
    bool changed = false;
    for (size_t i = 0; i < kColorPaletteCount; ++i) {
        const D2D1_COLOR_F opaque = WithAlpha(palette[i], 1.0f); // swatches are always solid wells
        if (!SameColor(opaque, config_.palette[i])) {
            config_.palette[i] = opaque;
            changed = true;
        }
    }
    if (changed && visible_ && surface_) {
        Render();
    }
}

void FloatingToolbox::UpdateConfig(const AppConfig& config) {
    AppConfig next = config;
    for (D2D1_COLOR_F& c : next.palette) {
        c.a = 1.0f;
    }
    const bool visualChanged = !SameVisualConfig(next, config_);
    config_ = next; // non-visual fields (hotkeys, glow, ...) are kept silently
    captureAffinity_.Apply(hwnd_, config_.showUiInCapture, L"FloatingToolbox");
    if (visualChanged && visible_ && surface_) {
        Render();
    }
}

bool FloatingToolbox::IsVisible() const {
    return visible_;
}

bool FloatingToolbox::IsDismissing() const {
    return dismissing_;
}

HWND FloatingToolbox::GetHwnd() const {
    return hwnd_;
}

uint64_t FloatingToolbox::GetPresentCount() const {
    return presentCount_;
}

float FloatingToolbox::GetBottomEdgeDip() const noexcept {
    if (scale_ > 0.0f && pillHeight_ > 0.0f) {
        return (topOffset_ + pillHeight_) / scale_;
    }
    return kTopOffsetDip + kBarHeightDip;
}

bool FloatingToolbox::ContainsScreenPoint(POINT screenPt) const {
    if (!visible_ || dismissing_ || !hwnd_) {
        return false;
    }
    POINT pt = screenPt;
    if (!ScreenToClient(hwnd_, &pt)) {
        return false;
    }
    return IsPointInPill(pt);
}

// ============================================================================
// Layout & resources
// ============================================================================

void FloatingToolbox::ComputeLayout(const MonitorInfo& monitor) {
    static_assert(kIconSelectAll + 1 == kIconCount, "one icon per tool, action, Row 2 toggle and Lasso action");
    const float s = std::max(0.5f, monitor.ScaleX());
    scale_ = s;
    shadowPadSide_ = std::round(kShadowPadSideDip * s);
    shadowPadTop_ = std::round(kShadowPadTopDip * s);
    shadowPadBottom_ = std::round(kShadowPadBottomDip * s);
    row1Height_ = std::round(kRow1HeightDip * s);
    row2Height_ = std::round(kRow2HeightDip * s);
    pillHeight_ = row1Height_ + row2Height_;
    topOffset_ = std::round(kTopOffsetDip * s);

    // Every coordinate is whole pixels. The inset is rounded first and the
    // square control edge derived from it, so the top and side insets are
    // identical and every control lands on the pixel grid at any DPI (an odd
    // remainder would otherwise put the squircles on half pixels and soften them).
    const float inset = std::round(kButtonInsetDip * s);
    const float buttonPx = std::max(1.0f, row1Height_ - 2.0f * inset);
    const float gapPx = std::round(kButtonGapDip * s);
    const float dividerMarginPx = std::round(kDividerMarginDip * s);
    buttonPx_ = buttonPx;
    chipPx_ = std::max(1.0f, std::min(row2Height_ - 2.0f, std::round(kChipDip * s)));
    readoutWidthPx_ = std::round(kReadoutWidthDip * s);
    readoutHeightPx_ = std::min(chipPx_, std::round(kReadoutHeightDip * s));

    const float pillTop = shadowPadTop_;
    const float buttonTop = pillTop + inset;
    float x = shadowPadSide_ + inset;

    // Row 1: 8 tools | 5 global actions. It alone fixes the bar width, so
    // switching tools (which only re-flows Row 2) never resizes the shell.
    controlCount_ = 0;
    const auto place = [&](ControlKind kind, size_t id) {
        Control& c = controls_[controlCount_++];
        c.kind = kind;
        c.id = static_cast<uint8_t>(id);
        c.rect = D2D1::RectF(x, buttonTop, x + buttonPx, buttonTop + buttonPx);
        x += buttonPx;
    };
    for (size_t i = 0; i < kToolCount; ++i) {
        if (i > 0) {
            x += gapPx;
        }
        place(ControlKind::Tool, i);
    }
    x += dividerMarginPx;
    row1Divider_ = std::floor(x);
    x += 1.0f + dividerMarginPx;
    for (size_t i = 0; i < kActionCount; ++i) {
        if (i > 0) {
            x += gapPx;
        }
        place(ControlKind::Action, i);
    }
    x += inset;

    pillWidth_ = std::ceil(x - shadowPadSide_ - 0.01f);
    pillRect_ = D2D1::RectF(shadowPadSide_, pillTop, shadowPadSide_ + pillWidth_, pillTop + pillHeight_);
    rowSplitY_ = pillTop + row1Height_;

    // Asymmetric apron: the elevation shadow falls downward, so the bottom pad
    // holds the ambient layer's full 3-sigma + drop and nothing ever clips.
    swapWidth_ = static_cast<UINT>(pillWidth_ + 2.0f * shadowPadSide_);
    swapHeight_ = static_cast<UINT>(shadowPadTop_ + pillHeight_ + shadowPadBottom_);

    // The window spans from the monitor top to just below the resting bar's
    // shadow, so the bar slides in from above without clipping at rest.
    windowWidth_ = static_cast<int>(swapWidth_);
    windowHeight_ = static_cast<int>(topOffset_ + pillHeight_ + shadowPadBottom_);

    // Content visual offsets: the bar's top sits at visualOffset + shadowPadTop_.
    visualRestY_ = topOffset_ - shadowPadTop_;
    visualHiddenY_ = std::round(kHiddenOffsetDip * s) - shadowPadTop_;

    LayoutRow2();
}

// Row 2: the active tool's contextual controls, horizontally centred in the
// fixed-width shell. Runs on Show() and whenever state_.tool changes.
void FloatingToolbox::LayoutRow2() {
    struct Item {
        ControlKind kind;
        uint8_t id;
        float width;
        float gapBefore;
        bool dividerBefore;
    };
    std::array<Item, kMaxRow2Controls> items{};
    size_t count = 0;
    const float s = scale_;
    const float swatchPx = std::max(1.0f, std::round(kSwatchPitchDip * s));
    const float chipGapPx = std::round(kChipGapDip * s);
    const float readoutGapPx = std::round(kReadoutGapDip * s);
    const float dividerMarginPx = std::round(kDividerMarginDip * s);

    bool pendingDivider = false;
    const auto divider = [&]() { pendingDivider = true; };
    const auto add = [&](ControlKind kind, size_t id, float width, float gap) {
        if (count >= items.size()) {
            return;
        }
        const bool firstInGroup = pendingDivider || count == 0;
        items[count++] = Item{ kind, static_cast<uint8_t>(id), width, firstInGroup ? 0.0f : gap, pendingDivider };
        pendingDivider = false;
    };
    const auto addSwatches = [&]() {
        for (size_t i = 0; i < kColorPaletteCount; ++i) {
            add(ControlKind::Color, i, swatchPx, 0.0f);
        }
    };
    const auto addSizes = [&]() {
        for (size_t i = 0; i < kSizeCount; ++i) {
            add(ControlKind::Size, i, chipPx_, chipGapPx);
        }
    };
    const auto addToggle = [&](ToggleKind toggle) {
        add(ControlKind::Toggle, static_cast<size_t>(toggle), chipPx_, chipGapPx);
    };

    switch (state_.tool) {
    case ToolType::Pen:
        addSwatches();
        divider();
        addSizes();
        divider();
        addToggle(ToggleKind::Smoothing);
        add(ControlKind::SizeReadout, 0, readoutWidthPx_, readoutGapPx);
        break;
    case ToolType::Highlighter:
        addSwatches();
        divider();
        addSizes();
        divider();
        add(ControlKind::OpacityPill, 0, readoutWidthPx_, 0.0f);
        break;
    case ToolType::Line:
        addSwatches();
        divider();
        addToggle(ToggleKind::Dashed);
        divider();
        addSizes();
        break;
    case ToolType::Arrow:
        addSwatches();
        divider();
        addToggle(ToggleKind::Dashed);
        addToggle(ToggleKind::DoubleArrow);
        divider();
        addSizes();
        break;
    case ToolType::Rectangle:
        addSwatches();
        divider();
        addToggle(ToggleKind::Fill);
        addToggle(ToggleKind::Dashed);
        addToggle(ToggleKind::Rounded);
        divider();
        addSizes();
        break;
    case ToolType::Ellipse:
        addSwatches();
        divider();
        addToggle(ToggleKind::Fill);
        addToggle(ToggleKind::Dashed);
        divider();
        addSizes();
        break;
    case ToolType::Lasso: {
        const auto addAction = [&](SelectionActionKind action) {
            add(ControlKind::SelectionAction, static_cast<size_t>(action), chipPx_, chipGapPx);
        };
        add(ControlKind::SelectionReadout, 0, std::round(kSelectionReadoutWidthDip * s), 0.0f);
        divider();
        addAction(SelectionActionKind::Duplicate);
        addAction(SelectionActionKind::Copy);
        addAction(SelectionActionKind::Paste);
        addAction(SelectionActionKind::Delete);
        divider();
        addAction(SelectionActionKind::SelectAll);
        break;
    }
    case ToolType::Eraser:
    default:
        addToggle(ToggleKind::WholeStroke);
        divider();
        addSizes();
        divider();
        add(ControlKind::SizeReadout, 0, readoutWidthPx_, 0.0f);
        break;
    }

    const float dividerSpan = 2.0f * dividerMarginPx + 1.0f;
    float total = 0.0f;
    for (size_t i = 0; i < count; ++i) {
        total += items[i].gapBefore + items[i].width + (items[i].dividerBefore ? dividerSpan : 0.0f);
    }

    const float centerX = (pillRect_.left + pillRect_.right) * 0.5f;
    const float chipTop = rowSplitY_ + std::round((row2Height_ - chipPx_) * 0.5f);
    float x = std::round(centerX - total * 0.5f);

    controlCount_ = kRow1Count;
    row2DividerCount_ = 0;
    for (size_t i = 0; i < count; ++i) {
        const Item& item = items[i];
        if (item.dividerBefore && row2DividerCount_ < row2Dividers_.size()) {
            x += dividerMarginPx;
            row2Dividers_[row2DividerCount_++] = std::floor(x);
            x += 1.0f + dividerMarginPx;
        }
        x += item.gapBefore;
        Control& c = controls_[controlCount_++];
        c.kind = item.kind;
        c.id = item.id;
        c.rect = D2D1::RectF(x, chipTop, x + item.width, chipTop + chipPx_);
        x += item.width;
    }

    if (hoveredIndex_ >= static_cast<int>(controlCount_)) {
        hoveredIndex_ = -1;
    }
    if (pressedIndex_ >= static_cast<int>(controlCount_)) {
        pressedIndex_ = -1;
    }
}

bool FloatingToolbox::AllocateResources() {
    ID2D1DeviceContext* context = graphics_->GetD2DContext();
    IDCompositionDevice* dcomp = graphics_->GetDCompDevice();
    if (!context || !dcomp) {
        return false;
    }

    // 1. DirectComposition surface + offscreen D2D bitmap. Using IDCompositionSurface
    //    instead of a flip-model swap chain prevents UI overlays (especially when
    //    showUiInCapture clears WDA_EXCLUDEFROMCAPTURE) from getting promoted to MPO
    //    planes and triggering FreeSync/VRR refresh drops or Present(0, 0) stalls.
    HRESULT hr = dcomp->CreateSurface(swapWidth_, swapHeight_, DXGI_FORMAT_B8G8R8A8_UNORM,
                                      DXGI_ALPHA_MODE_PREMULTIPLIED, &surface_);
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: CreateSurface", hr);
        return false;
    }

    // 2. Offscreen D2D render target (must remain drawable so PresentBitmapToDCompSurface can blit it).
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    hr = context->CreateBitmap(D2D1::SizeU(swapWidth_, swapHeight_), nullptr, 0, &props, &backBitmap_);
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: CreateBitmap", hr);
        return false;
    }

    // 3. Brushes. Call through the base interface: ID2D1DeviceContext declares
    //    its own CreateGradientStopCollection overload set.
    ID2D1RenderTarget* renderTarget = context;
    hr = renderTarget->CreateSolidColorBrush(kGlassBottom, &brush_);
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: CreateSolidColorBrush", hr);
        return false;
    }
    const auto makeGradient = [&](const D2D1_GRADIENT_STOP* stops, UINT32 count, D2D1_POINT_2F start,
                                  D2D1_POINT_2F end, ComPtr<ID2D1GradientStopCollection>& outStops,
                                  ComPtr<ID2D1LinearGradientBrush>& outBrush) {
        HRESULT ghr = renderTarget->CreateGradientStopCollection(stops, count, D2D1_GAMMA_2_2,
                                                                 D2D1_EXTEND_MODE_CLAMP, &outStops);
        if (FAILED(ghr)) {
            DebugLogHr(L"FloatingToolbox: CreateGradientStopCollection", ghr);
            return false;
        }
        ghr = renderTarget->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(start, end),
                                                      outStops.Get(), &outBrush);
        if (FAILED(ghr)) {
            DebugLogHr(L"FloatingToolbox: CreateLinearGradientBrush", ghr);
            return false;
        }
        return true;
    };
    const D2D1_POINT_2F pillTop = Pt(0.0f, pillRect_.top);
    const D2D1_POINT_2F pillBottom = Pt(0.0f, pillRect_.bottom);

    // Translucent graphite vibrancy, a touch deeper toward the bottom edge.
    const D2D1_GRADIENT_STOP glass[] = {
        { 0.00f, kGlassTop },
        { 1.00f, kGlassBottom },
    };
    const D2D1_GRADIENT_STOP glassOpaque[] = {
        { 0.00f, WithAlpha(kGlassTop, kGlassOpaqueTopAlpha) },
        { 1.00f, WithAlpha(kGlassBottom, kGlassOpaqueBottomAlpha) },
    };
    // Barely-there top light that fades out within the first quarter, so the
    // top row never reads as a bright glare band.
    const D2D1_GRADIENT_STOP sheen[] = {
        { 0.00f, { 1.0f, 1.0f, 1.0f, 0.022f } },
        { 0.24f, { 1.0f, 1.0f, 1.0f, 0.0f } },
        { 1.00f, { 1.0f, 1.0f, 1.0f, 0.0f } },
    };
    // Whisper-thin glass edge: a faint top catchlight, near-invisible flanks
    // and a soft bottom refraction (no bright double ring).
    const D2D1_GRADIENT_STOP rim[] = {
        { 0.00f, { 1.0f, 1.0f, 1.0f, 0.10f } },
        { 0.25f, { 1.0f, 1.0f, 1.0f, 0.045f } },
        { 0.55f, { 1.0f, 1.0f, 1.0f, 0.030f } },
        { 1.00f, { 1.0f, 1.0f, 1.0f, 0.055f } },
    };
    // Active chip inner rim, in button-local coordinates (chips are drawn
    // translated, and every chip has the same square size).
    const D2D1_GRADIENT_STOP chipRim[] = {
        { 0.00f, { 1.0f, 1.0f, 1.0f, 0.11f } },
        { 1.00f, { 1.0f, 1.0f, 1.0f, 0.02f } },
    };
    if (!makeGradient(glass, 2, pillTop, pillBottom, glassStops_, glassBrush_) ||
        !makeGradient(glassOpaque, 2, pillTop, pillBottom, glassOpaqueStops_, glassOpaqueBrush_) ||
        !makeGradient(sheen, 3, pillTop, pillBottom, sheenStops_, sheenBrush_) ||
        !makeGradient(rim, 4, pillTop, pillBottom, rimStops_, rimBrush_) ||
        !makeGradient(chipRim, 2, Pt(0.0f, 0.0f), Pt(0.0f, buttonPx_), chipRimStops_, chipRimBrush_)) {
        return false;
    }

    // Frost grain: optional, the glass is complete without it.
    CreateGrainBrush(context);

    // Continuous squircle geometries for the toolbar shell / single glass clip,
    // the specular inner bevel (1 px stroke on -0.75 px: covers -0.25..-1.25),
    // the outer dark hairline (1 px stroke on +0.25 px: covers +0.75..-0.25, so
    // the two strokes abut exactly without a muddy overlap seam), the squircles
    // shared by every Row 1 control and every Row 2 chip, and the readout capsule.
    if (iconFactory_) {
        const float outerR = kOuterSquircleRadiusDip * scale_;
        const float btnR = kButtonSquircleRadiusDip * scale_;
        const D2D1_RECT_F buttonRect = D2D1::RectF(0.0f, 0.0f, buttonPx_, buttonPx_);
        const D2D1_RECT_F chipRect = D2D1::RectF(0.0f, 0.0f, chipPx_, chipPx_);
        pillGeometry_ = BuildSquircleGeometry(iconFactory_.Get(), pillRect_, outerR);
        pillInnerGeometry_ = BuildSquircleGeometry(iconFactory_.Get(), Inflate(pillRect_, -0.75f, -0.75f),
                                                   std::max(1.0f, outerR - 0.75f));
        pillOuterGeometry_ =
            BuildSquircleGeometry(iconFactory_.Get(), Inflate(pillRect_, 0.25f, 0.25f), outerR + 0.25f);
        buttonGeometry_ = BuildSquircleGeometry(iconFactory_.Get(), buttonRect, btnR);
        buttonRimGeometry_ = BuildSquircleGeometry(iconFactory_.Get(), Inflate(buttonRect, -0.5f, -0.5f),
                                                   std::max(1.0f, btnR - 0.5f));
        chipGeometry_ = BuildSquircleGeometry(iconFactory_.Get(), chipRect, btnR);
        chipRimGeometry_ = BuildSquircleGeometry(iconFactory_.Get(), Inflate(chipRect, -0.5f, -0.5f),
                                                 std::max(1.0f, btnR - 0.5f));
        readoutGeometry_ = BuildSquircleGeometry(
            iconFactory_.Get(), D2D1::RectF(0.0f, 0.0f, readoutWidthPx_, readoutHeightPx_), readoutHeightPx_ * 0.5f);
    }

    // Readout text: optional, the pills simply stay blank without it.
    CreateTextResources();

    // Elevation shadow: optional, the keyline keeps the pill crisp without it.
    BakeShadow();

    // 4. Composition tree: target -> root -> content(swap chain, effect group).
    hr = dcomp->CreateTargetForHwnd(hwnd_, TRUE, &dcompTarget_);
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: CreateTargetForHwnd", hr);
        return false;
    }
    hr = dcomp->CreateVisual(&rootVisual_);
    if (SUCCEEDED(hr)) {
        hr = dcomp->CreateVisual(&contentVisual_);
    }
    if (SUCCEEDED(hr)) {
        hr = dcomp->CreateEffectGroup(&effectGroup_);
    }
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: create composition objects", hr);
        return false;
    }

    hr = contentVisual_->SetContent(surface_.Get());
    if (SUCCEEDED(hr)) {
        hr = contentVisual_->SetOffsetX(0.0f);
    }
    if (SUCCEEDED(hr)) {
        hr = contentVisual_->SetOffsetY(visualHiddenY_);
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
        DebugLogHr(L"FloatingToolbox: build composition tree", hr);
        return false;
    }
    return true;
}

void FloatingToolbox::ReleaseResources() {
    if (graphics_ && graphics_->GetD2DContext()) {
        graphics_->GetD2DContext()->SetTarget(nullptr);
    }

    IDCompositionDevice* dcomp = graphics_ ? graphics_->GetDCompDevice() : nullptr;
    const bool hadComposition = dcompTarget_ || rootVisual_ || contentVisual_;
    if (contentVisual_) {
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
    contentVisual_.Reset();
    rootVisual_.Reset();
    if (hadComposition && dcomp) {
        // Flush the target's destruction so the HWND can be re-targeted on
        // the next Show().
        dcomp->Commit();
    }

    backdropBitmap_.Reset();
    shadowBitmap_.Reset();
    readoutFormat_.Reset();
    readoutGeometry_.Reset();
    chipRimGeometry_.Reset();
    chipGeometry_.Reset();
    buttonRimGeometry_.Reset();
    buttonGeometry_.Reset();
    pillOuterGeometry_.Reset();
    pillInnerGeometry_.Reset();
    pillGeometry_.Reset();
    chipRimBrush_.Reset();
    chipRimStops_.Reset();
    rimBrush_.Reset();
    rimStops_.Reset();
    sheenBrush_.Reset();
    sheenStops_.Reset();
    grainBrush_.Reset();
    grainBitmap_.Reset();
    glassOpaqueBrush_.Reset();
    glassOpaqueStops_.Reset();
    glassBrush_.Reset();
    glassStops_.Reset();
    brush_.Reset();
    backBitmap_.Reset();
    surface_.Reset();
}

// Tiny crisp readout face for the Row 2 pills ("6 px", "35%", "32 px"):
// Segoe UI Variable Text (classic Segoe UI fallback), Medium, sized in physical
// pixels for the current monitor. CPU-only; recreated per Show().
bool FloatingToolbox::CreateTextResources() {
    readoutFormat_.Reset();
    if (!dwriteFactory_) {
        return false;
    }

    constexpr wchar_t kVariableFamily[] = L"Segoe UI Variable Text";
    constexpr wchar_t kClassicFamily[] = L"Segoe UI";
    bool variable = false;
    ComPtr<IDWriteFontCollection> fonts;
    if (SUCCEEDED(dwriteFactory_->GetSystemFontCollection(&fonts, FALSE)) && fonts) {
        UINT32 index = 0;
        BOOL exists = FALSE;
        variable = SUCCEEDED(fonts->FindFamilyName(kVariableFamily, &index, &exists)) && exists != FALSE;
    }

    const float size = kReadoutFontDip * scale_;
    HRESULT hr = dwriteFactory_->CreateTextFormat(variable ? kVariableFamily : kClassicFamily, nullptr,
                                                  DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL,
                                                  DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &readoutFormat_);
    bool useAxes = variable;
    if (FAILED(hr) && variable) {
        useAxes = false;
        hr = dwriteFactory_->CreateTextFormat(kClassicFamily, nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
                                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size,
                                              L"en-us", &readoutFormat_);
    }
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: CreateTextFormat", hr);
        readoutFormat_.Reset();
        return false;
    }
    readoutFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    readoutFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    readoutFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    // The variable face ships only Regular / Semibold / Bold named instances;
    // pin the weight axis so Medium (500) renders as Medium.
    if (useAxes) {
        ComPtr<IDWriteTextFormat3> format3;
        if (SUCCEEDED(readoutFormat_.As(&format3))) {
            const DWRITE_FONT_AXIS_VALUE axis{ DWRITE_FONT_AXIS_TAG_WEIGHT,
                                               static_cast<float>(DWRITE_FONT_WEIGHT_MEDIUM) };
            format3->SetFontAxisValues(&axis, 1);
        }
    }
    return true;
}

// Builds the tiny tileable frost-grain texture: deterministic triangular noise
// in a 64x64 premultiplied tile at ~2.2% coverage whose grey level swings
// +-1.5% luminance around mid-grey. Wrapped in a bitmap brush it etches the
// glass and dithers away gradient banding; created per Show(), freed on hide.
bool FloatingToolbox::CreateGrainBrush(ID2D1DeviceContext* context) {
    grainBrush_.Reset();
    grainBitmap_.Reset();

    std::vector<uint32_t> pixels(static_cast<size_t>(kGrainTilePx) * kGrainTilePx);
    uint32_t seed = 0x9E3779B9u;
    const auto next = [&seed]() {
        // xorshift32: fixed seed, so every Show() renders identical grain.
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        return static_cast<float>(seed >> 8) * (1.0f / 16777216.0f);
    };
    const float alphaByte = std::round(kGrainAlpha * 255.0f);
    for (uint32_t& px : pixels) {
        const float n = next() + next() - 1.0f; // triangular in [-1, 1]
        const float grey = std::clamp(0.5f + n * kGrainLuminanceSpan, 0.0f, 1.0f);
        const auto c = static_cast<uint32_t>(std::min(alphaByte, std::round(grey * alphaByte)));
        const auto a = static_cast<uint32_t>(alphaByte);
        px = (a << 24) | (c << 16) | (c << 8) | c; // premultiplied BGRA
    }

    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    HRESULT hr = context->CreateBitmap(D2D1::SizeU(kGrainTilePx, kGrainTilePx), pixels.data(),
                                       kGrainTilePx * sizeof(uint32_t), &props, &grainBitmap_);
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: CreateBitmap (frost grain)", hr);
        grainBitmap_.Reset();
        return false;
    }
    hr = context->CreateBitmapBrush(
        grainBitmap_.Get(),
        D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP,
                                     D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR),
        &grainBrush_);
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: CreateBitmapBrush (frost grain)", hr);
        grainBrush_.Reset();
        grainBitmap_.Reset();
        return false;
    }
    return true;
}

// Bakes the floating-HUD elevation (soft ambient drop + tight key + crisp
// contact shadow) into a swap-chain-sized bitmap once per Show(). The pill's
// own footprint is cut out, so translucent glass never darkens over it.
bool FloatingToolbox::BakeShadow() {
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
    const float outerR = kOuterSquircleRadiusDip * s;
    const D2D1_ROUNDED_RECT fallbackPill = D2D1::RoundedRect(pillRect_, outerR, outerR);

    context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    context->SetTransform(D2D1::Matrix3x2F::Identity());

    // 1. Opaque squircle silhouette.
    context->SetTarget(silhouette.Get());
    context->BeginDraw();
    context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
    if (pillGeometry_) {
        context->FillGeometry(pillGeometry_.Get(), brush_.Get());
    } else {
        context->FillRoundedRectangle(fallbackPill, brush_.Get());
    }
    HRESULT hr = context->EndDraw();
    context->SetTarget(nullptr);
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: EndDraw (shadow silhouette)", hr);
        return false;
    }

    // 2. Layered Gaussian shadows of the silhouette.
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
            DebugLogHr(L"FloatingToolbox: create shadow effect", hr);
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
    // 3. Punch out the squircle footprint.
    context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    if (pillGeometry_) {
        context->FillGeometry(pillGeometry_.Get(), brush_.Get());
    } else {
        context->FillRoundedRectangle(fallbackPill, brush_.Get());
    }
    context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    hr = context->EndDraw();
    context->SetTarget(nullptr);
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: EndDraw (shadow bake)", hr);
        return false;
    }

    shadowBitmap_ = std::move(baked);
    return true;
}

// Bakes the macOS frosted-glass vibrancy sample: the frozen desktop directly
// behind the resting pill, cropped with a 3-sigma apron (edge-clamped at the
// monitor border so the glass never darkens), Gaussian blurred, saturated, and
// stored in a pill-sized bitmap. Runs once per Show(); Render() only blits it.
bool FloatingToolbox::BakeBackdrop(ID2D1Bitmap1* source) {
    backdropBitmap_.Reset();
    ID2D1DeviceContext* context = graphics_ ? graphics_->GetD2DContext() : nullptr;
    if (!context || !source || pillWidth_ < 1.0f || pillHeight_ < 1.0f) {
        return false;
    }
    const D2D1_SIZE_U srcSize = source->GetPixelSize();
    if (srcSize.width == 0 || srcSize.height == 0) {
        return false;
    }

    // Resting pill in monitor-relative physical pixels; mirrors Show()'s window
    // placement exactly (window x uses the same integer centring).
    const float originX = static_cast<float>((monitor_.Width() - windowWidth_) / 2) + pillRect_.left;
    const float originY = visualRestY_ + pillRect_.top;
    const UINT width = static_cast<UINT>(std::ceil(pillWidth_));
    const UINT height = static_cast<UINT>(std::ceil(pillHeight_));
    const float sigma = kBackdropBlurSigmaDip * scale_;
    const float pad = std::ceil(3.0f * sigma);

    const D2D1_RECT_F cropRect = D2D1::RectF(
        std::max(0.0f, originX - pad),
        std::max(0.0f, originY - pad),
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
        DebugLogHr(L"FloatingToolbox: build backdrop effect graph", hr);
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
        // E.g. a bitmap from another (lost) device: fall back to the dense tint.
        DebugLogHr(L"FloatingToolbox: EndDraw (backdrop bake)", hr);
        return false;
    }

    backdropBitmap_ = std::move(baked);
    return true;
}

// ============================================================================
// DirectComposition animation
// ============================================================================

void FloatingToolbox::CurrentMotionValues(float& y, float& opacity) const {
    if (motion_.duration <= 0.0) {
        y = motion_.toY;
        opacity = motion_.toOpacity;
        return;
    }
    const double u = std::clamp((NowSeconds() - motion_.startSec) / motion_.duration, 0.0, 1.0);
    const double inv = 1.0 - u;
    const double eased = motion_.easeOut ? (1.0 - inv * inv * inv) : (u * u * u);
    y = motion_.fromY + static_cast<float>(eased) * (motion_.toY - motion_.fromY);
    opacity = motion_.fromOpacity + static_cast<float>(eased) * (motion_.toOpacity - motion_.fromOpacity);
}

bool FloatingToolbox::StartMotion(float toY, float toOpacity, bool easeOut, bool fromCurrent) {
    IDCompositionDevice* dcomp = graphics_ ? graphics_->GetDCompDevice() : nullptr;
    if (!dcomp || !contentVisual_ || !effectGroup_) {
        return false;
    }

    float fromY = visualHiddenY_;
    float fromOpacity = 0.0f;
    if (fromCurrent) {
        CurrentMotionValues(fromY, fromOpacity);
    }

    // Scale the duration by the distance still to travel so a reversed,
    // half-finished animation keeps the same perceived speed.
    const float travel = std::fabs(visualRestY_ - visualHiddenY_);
    const double fraction = travel > 0.0f
        ? std::clamp(static_cast<double>(std::fabs(toY - fromY) / travel), 0.0, 1.0)
        : 0.0;
    const double duration = fromCurrent ? kAnimSeconds * std::max(fraction, 0.35) : kAnimSeconds;

    const auto apply = [&](float start, float end, auto&& setter) -> HRESULT {
        ComPtr<IDCompositionAnimation> anim;
        HRESULT hr = dcomp->CreateAnimation(&anim);
        if (FAILED(hr)) {
            return hr;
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
        hr = anim->AddCubic(0.0, start, c1, c2, c3);
        if (SUCCEEDED(hr)) {
            hr = anim->End(d, end);
        }
        if (SUCCEEDED(hr)) {
            hr = setter(anim.Get());
        }
        return hr;
    };

    HRESULT hr = apply(fromY, toY, [&](IDCompositionAnimation* a) { return contentVisual_->SetOffsetY(a); });
    if (SUCCEEDED(hr)) {
        hr = apply(fromOpacity, toOpacity, [&](IDCompositionAnimation* a) { return effectGroup_->SetOpacity(a); });
    }
    if (SUCCEEDED(hr)) {
        hr = dcomp->Commit();
    }
    if (FAILED(hr)) {
        DebugLogHr(L"FloatingToolbox: start composition animation", hr);
        return false;
    }

    motion_.startSec = NowSeconds();
    motion_.duration = duration;
    motion_.fromY = fromY;
    motion_.toY = toY;
    motion_.fromOpacity = fromOpacity;
    motion_.toOpacity = toOpacity;
    motion_.easeOut = easeOut;
    return true;
}

// ============================================================================
// Rendering
// ============================================================================

void FloatingToolbox::DrawIcon(ID2D1DeviceContext* context, size_t icon, D2D1_POINT_2F center, float iconDip,
                               const D2D1_COLOR_F& color, const D2D1_COLOR_F* accentColor) {
    const IconGeometry& geo = icons_[icon];
    const float k = scale_ * iconDip / kIconGrid;
    const float half = kIconGrid * 0.5f * k;
    context->SetTransform(D2D1::Matrix3x2F::Scale(k, k) *
                          D2D1::Matrix3x2F::Translation(std::round(center.x - half),
                                                        std::round(center.y - half)));

    if (geo.fill && geo.fillAlpha > 0.0f) {
        brush_->SetColor(WithAlpha(color, color.a * geo.fillAlpha));
        context->FillGeometry(geo.fill.Get(), brush_.Get());
    }
    if (geo.stroke) {
        brush_->SetColor(color);
        context->DrawGeometry(geo.stroke.Get(), brush_.Get(), kIconStrokeGrid, strokeStyle_.Get());
    }
    // Ink accent last, so a solid nib tip cleanly covers the outline beneath it.
    if (geo.accent && accentColor) {
        brush_->SetColor(WithAlpha(*accentColor, accentColor->a * (color.a < 0.5f ? color.a : 1.0f)));
        if (geo.accentFilled) {
            context->FillGeometry(geo.accent.Get(), brush_.Get());
        }
        if (geo.accentWidth > 0.0f) {
            context->DrawGeometry(geo.accent.Get(), brush_.Get(), geo.accentWidth, strokeStyle_.Get());
        }
    }
    context->SetTransform(D2D1::Matrix3x2F::Identity());
}

// Fills one square control's concentric squircle. Row 1 controls and Row 2
// chips each share one cached origin geometry; only the translation changes.
void FloatingToolbox::FillButtonSquircle(ID2D1DeviceContext* context, const D2D1_RECT_F& rect,
                                         const D2D1_COLOR_F& color) {
    const float radius = kButtonSquircleRadiusDip * scale_;
    const float w = rect.right - rect.left;
    ID2D1Geometry* geometry = nullptr;
    if (std::fabs(w - buttonPx_) < 0.5f) {
        geometry = buttonGeometry_.Get();
    } else if (std::fabs(w - chipPx_) < 0.5f) {
        geometry = chipGeometry_.Get();
    }
    brush_->SetColor(color);
    context->SetTransform(D2D1::Matrix3x2F::Translation(rect.left, rect.top));
    if (geometry) {
        context->FillGeometry(geometry, brush_.Get());
    } else {
        context->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, rect.bottom - rect.top), radius, radius), brush_.Get());
    }
    context->SetTransform(D2D1::Matrix3x2F::Identity());
}

// Elevated macOS frosted-glass squircle selection chip: 1 px downward contact
// shadow, translucent white glass body and a top-lit specular inner rim.
void FloatingToolbox::DrawActiveChip(ID2D1DeviceContext* context, const D2D1_RECT_F& rect, float boost) {
    const float drop = std::max(1.0f, std::round(scale_));
    D2D1_RECT_F shadowRect = rect;
    shadowRect.top += drop;
    shadowRect.bottom += drop;
    FillButtonSquircle(context, shadowRect, kChipShadow);
    FillButtonSquircle(context, rect, WithAlpha(kChipFill, kChipFill.a + boost));

    if (chipRimBrush_) {
        const float w = rect.right - rect.left;
        const float h = rect.bottom - rect.top;
        ID2D1Geometry* rim = nullptr;
        if (std::fabs(w - buttonPx_) < 0.5f) {
            rim = buttonRimGeometry_.Get();
        } else if (std::fabs(w - chipPx_) < 0.5f) {
            rim = chipRimGeometry_.Get();
        }
        const float radius = std::max(1.0f, kButtonSquircleRadiusDip * scale_ - 0.5f);
        // The rim gradient is authored for the 34 DIP button; scale it to this chip.
        const float sy = buttonPx_ > 0.0f ? h / buttonPx_ : 1.0f;
        chipRimBrush_->SetTransform(D2D1::Matrix3x2F::Scale(1.0f, sy));
        context->SetTransform(D2D1::Matrix3x2F::Translation(rect.left, rect.top));
        if (rim) {
            context->DrawGeometry(rim, chipRimBrush_.Get(), 1.0f);
        } else {
            context->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), radius, radius),
                chipRimBrush_.Get(), 1.0f);
        }
        context->SetTransform(D2D1::Matrix3x2F::Identity());
        chipRimBrush_->SetTransform(D2D1::Matrix3x2F::Identity());
    }
}

// Live readout capsule ("6 px", "35%", "32 px"): a recessed frosted well with a
// hairline edge and tabular DirectWrite digits, vertically centred in its
// chip-height hit rect. `emphasized` marks the clickable opacity pill.
void FloatingToolbox::DrawReadout(ID2D1DeviceContext* context, const D2D1_RECT_F& hitRect, const wchar_t* text,
                                  bool emphasized, bool hovered, bool pressed) {
    const float w = hitRect.right - hitRect.left;
    const float h = readoutHeightPx_;
    const float top = hitRect.top + std::round(((hitRect.bottom - hitRect.top) - h) * 0.5f);
    const D2D1_RECT_F pill = D2D1::RectF(hitRect.left, top, hitRect.left + w, top + h);

    D2D1_COLOR_F well = emphasized ? kReadoutWellEmphasized : kReadoutWell;
    D2D1_COLOR_F edge = kReadoutEdge;
    if (pressed) {
        well = WithAlpha(kPressedWash, kPressedWash.a + (emphasized ? 0.06f : 0.0f));
        edge.a += 0.08f;
    } else if (hovered) {
        well = emphasized ? WithAlpha(kReadoutWellEmphasized, kReadoutWellEmphasized.a + 0.06f) : kHoverWash;
        edge.a += 0.06f;
    }

    context->SetTransform(D2D1::Matrix3x2F::Translation(pill.left, pill.top));
    brush_->SetColor(well);
    if (readoutGeometry_ && std::fabs(w - readoutWidthPx_) < 0.5f) {
        context->FillGeometry(readoutGeometry_.Get(), brush_.Get());
    } else {
        context->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, h), h * 0.5f, h * 0.5f),
                                      brush_.Get());
    }
    brush_->SetColor(edge);
    context->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), h * 0.5f - 0.5f, h * 0.5f - 0.5f),
        brush_.Get(), 1.0f);
    context->SetTransform(D2D1::Matrix3x2F::Identity());

    if (!dwriteFactory_ || !readoutFormat_ || !text) {
        return;
    }
    const auto length = static_cast<UINT32>(std::wcslen(text));
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwriteFactory_->CreateTextLayout(text, length, readoutFormat_.Get(), w, h, &layout))) {
        return;
    }
    if (tabularTypography_) {
        layout->SetTypography(tabularTypography_.Get(), DWRITE_TEXT_RANGE{ 0, length });
    }
    D2D1_COLOR_F ink = emphasized ? kReadoutTextEmphasized : kReadoutText;
    if (hovered || pressed) {
        ink.a = std::min(1.0f, ink.a + (emphasized ? 0.10f : 0.30f));
    }
    brush_->SetColor(ink);
    context->DrawTextLayout(Pt(pill.left, pill.top), layout.Get(), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
}

bool FloatingToolbox::Render(bool commit) {
    if (!surface_ || !backBitmap_ || !brush_) {
        return false;
    }
    captureAffinity_.Apply(hwnd_, config_.showUiInCapture, L"FloatingToolbox");

    ID2D1DeviceContext* context = graphics_->GetD2DContext();
    const float s = scale_;

    context->SetTarget(backBitmap_.Get());
    context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    context->SetTransform(D2D1::Matrix3x2F::Identity());
    context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    // Premultiplied transparent target: grayscale text AA (ClearType would fringe).
    const D2D1_TEXT_ANTIALIAS_MODE previousTextAa = context->GetTextAntialiasMode();
    context->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    context->BeginDraw();
    context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const float outerR = kOuterSquircleRadiusDip * s;
    const D2D1_ROUNDED_RECT fallbackPill = D2D1::RoundedRect(pillRect_, outerR, outerR);

    // --- Elevation shadow (baked once per Show()). ---------------------------
    if (shadowBitmap_) {
        const D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, static_cast<float>(swapWidth_),
                                             static_cast<float>(swapHeight_));
        context->DrawBitmap(shadowBitmap_.Get(), &full, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                            nullptr, nullptr);
    }

    // --- Frosted Liquid Glass body: one clip, every glass layer inside it. ---
    // Backdrop, graphite tint, frost grain and sheen all composite under a
    // single anti-aliased squircle mask, so the outer edge is resolved exactly
    // once (no double-bled fringe from filling the geometry repeatedly).
    const bool frosted = static_cast<bool>(backdropBitmap_);
    ID2D1Brush* tint = frosted ? glassBrush_.Get() : glassOpaqueBrush_.Get();
    if (pillGeometry_) {
        context->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), pillGeometry_.Get(),
                                                  D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
                           nullptr);
        if (frosted) {
            const D2D1_SIZE_U size = backdropBitmap_->GetPixelSize();
            const D2D1_RECT_F dest = D2D1::RectF(pillRect_.left, pillRect_.top,
                                                 pillRect_.left + static_cast<float>(size.width),
                                                 pillRect_.top + static_cast<float>(size.height));
            context->DrawBitmap(backdropBitmap_.Get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                                nullptr, nullptr);
        }
        if (tint) {
            context->FillRectangle(pillRect_, tint);
        }
        if (grainBrush_) {
            context->FillRectangle(pillRect_, grainBrush_.Get());
        }
        if (sheenBrush_) {
            context->FillRectangle(pillRect_, sheenBrush_.Get());
        }
        context->PopLayer();
    } else {
        // Geometry allocation failed: plain rounded glass, still single-shape.
        if (tint) {
            context->FillRoundedRectangle(fallbackPill, tint);
        }
        if (sheenBrush_) {
            context->FillRoundedRectangle(fallbackPill, sheenBrush_.Get());
        }
    }

    // --- Rim: dark outer hairline + Liquid Glass specular bevel. -------------
    // The two 1 px strokes abut at -0.25 px (see AllocateResources), so the
    // edge reads as one crisp seam rather than a muddy double line.
    brush_->SetColor(kKeyline);
    if (pillOuterGeometry_) {
        context->DrawGeometry(pillOuterGeometry_.Get(), brush_.Get(), 1.0f);
    } else {
        context->DrawRoundedRectangle(
            D2D1::RoundedRect(Inflate(pillRect_, 0.25f, 0.25f), outerR + 0.25f, outerR + 0.25f),
            brush_.Get(), 1.0f);
    }
    if (rimBrush_) {
        if (pillInnerGeometry_) {
            context->DrawGeometry(pillInnerGeometry_.Get(), rimBrush_.Get(), 1.0f);
        } else {
            context->DrawRoundedRectangle(
                D2D1::RoundedRect(Inflate(pillRect_, -0.75f, -0.75f), outerR - 0.75f, outerR - 0.75f),
                rimBrush_.Get(), 1.0f);
        }
    }

    // --- Hairlines: Tools | Actions, the row split, Row 2 groups. -----------
    const float row1Cy = pillRect_.top + row1Height_ * 0.5f;
    const float row2Cy = rowSplitY_ + row2Height_ * 0.5f;
    const float row1DividerHalf = std::round(kRow1DividerHeightDip * s * 0.5f);
    const float row2DividerHalf = std::round(kRow2DividerHeightDip * s * 0.5f);
    brush_->SetColor(kDivider);
    context->FillRectangle(D2D1::RectF(row1Divider_, row1Cy - row1DividerHalf, row1Divider_ + 1.0f,
                                       row1Cy + row1DividerHalf),
                           brush_.Get());
    for (size_t i = 0; i < row2DividerCount_; ++i) {
        const float dx = row2Dividers_[i];
        context->FillRectangle(D2D1::RectF(dx, row2Cy - row2DividerHalf, dx + 1.0f, row2Cy + row2DividerHalf),
                               brush_.Get());
    }
    const float hairlineInset = std::round(kRowHairlineInsetDip * s);
    brush_->SetColor(kRowHairline);
    context->FillRectangle(D2D1::RectF(pillRect_.left + hairlineInset, rowSplitY_, pillRect_.right - hairlineInset,
                                       rowSplitY_ + 1.0f),
                           brush_.Get());

    const auto isHovered = [this](size_t i) {
        return hoveredIndex_ == static_cast<int>(i) && IsControlInteractive(i);
    };
    const auto isPressed = [this](size_t i) {
        return pressedIndex_ == static_cast<int>(i) && hoveredIndex_ == static_cast<int>(i);
    };
    const auto chipBoost = [](bool hovered, bool pressed) {
        return pressed ? kChipPressedBoost : (hovered ? kChipHoverBoost : 0.0f);
    };
    const auto chrome = [&](const D2D1_RECT_F& rect, bool active, bool hovered, bool pressed) {
        if (active) {
            DrawActiveChip(context, rect, chipBoost(hovered, pressed));
        } else if (pressed || hovered) {
            FillButtonSquircle(context, rect, pressed ? kPressedWash : kHoverWash);
        }
    };
    const auto glyphColor = [](bool active, bool hovered) {
        return active ? kIconActive : (hovered ? kIconHover : kIconIdle);
    };

    const D2D1_COLOR_F inkColor = config_.palette[static_cast<size_t>(
        std::clamp(state_.colorIndex, 0, static_cast<int>(kColorPaletteCount) - 1))];
    const std::array<float, 3>& sizes = SizesForTool(config_, state_.tool);
    constexpr size_t kActionIcons[kActionCount] = { kIconUndo, kIconRedo, kIconClear, kIconSettings, kIconClose };
    constexpr size_t kSelectionIcons[kSelectionActionCount] = { kIconClone, kIconCopy, kIconPaste, kIconTrash,
                                                                kIconSelectAll };

    for (size_t i = 0; i < controlCount_; ++i) {
        const Control& control = controls_[i];
        const D2D1_RECT_F& r = control.rect;
        const D2D1_POINT_2F c = RectCenter(r);
        const bool hovered = isHovered(i);
        const bool pressed = isPressed(i);

        switch (control.kind) {
        case ControlKind::Tool: {
            // Row 1 tools: uniform 34 DIP square squircle controls.
            const bool active = static_cast<size_t>(state_.tool) == control.id;
            chrome(r, active, hovered, pressed);
            const size_t icon = kIconPen + control.id;
            const bool inked = icon == kIconPen || icon == kIconHighlighter;
            DrawIcon(context, icon, c, kIconDip, glyphColor(active, hovered), inked ? &inkColor : nullptr);
            break;
        }

        case ControlKind::Action: {
            // Row 1 actions: undo, clear, settings, close (same 34 DIP squircles).
            D2D1_COLOR_F iconColor = pressed ? kIconActive : (hovered ? kIconHover : kIconIdle);
            if (control.id == kActionSettings && state_.configOpen) {
                // Config panel open: same elevated frosted chip as the active tool.
                DrawActiveChip(context, r, chipBoost(hovered, pressed));
                iconColor = kIconActive;
            } else if (control.id == kActionClose) {
                // Clean at rest like its neighbours; warms to System Red on hover.
                if (pressed || hovered) {
                    FillButtonSquircle(context, r, pressed ? kClosePressedFill : kCloseHoverFill);
                }
            } else {
                chrome(r, false, hovered, pressed);
                if (!IsControlInteractive(i)) {
                    iconColor = WithAlpha(kIconIdle, kDisabledAlpha);
                }
            }
            DrawIcon(context, kActionIcons[std::min<size_t>(control.id, kActionCount - 1)], c, kIconDip, iconColor,
                     nullptr);
            break;
        }

        case ControlKind::Color: {
            const bool active = state_.colorIndex == static_cast<int>(control.id);
            const D2D1_COLOR_F swatch = config_.palette[std::min<size_t>(control.id, kColorPaletteCount - 1)];
            float radius = kSwatchDiameterDip * 0.5f * s;
            if (pressed) {
                radius *= 0.90f;
            } else if (hovered) {
                radius += 0.5f * s;
            }
            // Classic macOS concentric selection: white ring, transparent gap.
            if (active) {
                const float ringR =
                    kSwatchDiameterDip * 0.5f * s + (kSwatchRingGapDip + kSwatchRingDip * 0.5f) * s;
                brush_->SetColor(kSwatchRing);
                context->DrawEllipse(D2D1::Ellipse(c, ringR, ringR), brush_.Get(), kSwatchRingDip * s);
            }
            brush_->SetColor(kSwatchEdge);
            context->DrawEllipse(D2D1::Ellipse(c, radius + 0.5f, radius + 0.5f), brush_.Get(), 1.0f);
            brush_->SetColor(swatch);
            context->FillEllipse(D2D1::Ellipse(c, radius, radius), brush_.Get());
            brush_->SetColor(WithAlpha(kSwatchRim, hovered ? 0.22f : kSwatchRim.a));
            context->DrawEllipse(D2D1::Ellipse(c, radius - 0.5f, radius - 0.5f), brush_.Get(), 1.0f);
            break;
        }

        case ControlKind::Size: {
            // Monochrome size glyphs in 32 DIP chips; their diameter tracks the
            // live preset, so wheel tweaks show up in the dot itself.
            const size_t slot = std::min<size_t>(control.id, kSizeCount - 1);
            const bool active = SizeSlot(state_.size) == slot;
            chrome(r, active, hovered, pressed);
            float diameter = SizeGlyphDip(state_.tool, sizes[slot]) * s;
            if (pressed) {
                diameter *= 0.88f;
            }
            brush_->SetColor(glyphColor(active, hovered));
            if (state_.tool == ToolType::Eraser) {
                // Crisp outlined rings, proportional to the eraser footprint.
                const float stroke = kEraserRingStrokeDip * s;
                const float ringR = std::max(1.0f, (diameter - stroke) * 0.5f);
                context->DrawEllipse(D2D1::Ellipse(c, ringR, ringR), brush_.Get(), stroke);
            } else {
                const float dotR = diameter * 0.5f;
                context->FillEllipse(D2D1::Ellipse(c, dotR, dotR), brush_.Get());
            }
            break;
        }

        case ControlKind::Toggle: {
            const auto toggle = static_cast<ToggleKind>(control.id);
            const bool on = IsToggleOn(toggle);
            chrome(r, on, hovered, pressed);
            size_t icon = kIconSmoothing;
            switch (toggle) {
            case ToggleKind::Smoothing:
                icon = kIconSmoothing;
                break;
            case ToggleKind::Dashed:
                icon = kIconDashed;
                break;
            case ToggleKind::DoubleArrow:
                icon = kIconDoubleArrow;
                break;
            case ToggleKind::Fill:
                icon = state_.tool == ToolType::Ellipse ? kIconFillCircle : kIconFillSquare;
                break;
            case ToggleKind::Rounded:
                icon = kIconRounded;
                break;
            case ToggleKind::WholeStroke:
                icon = kIconWholeStroke;
                break;
            }
            // Fill wells flood with the ink colour while on; whole-stroke x warms to red when active.
            const D2D1_COLOR_F fillWell = on ? inkColor : WithAlpha(kIconIdle, 0.22f);
            const D2D1_COLOR_F wholeX =
                on ? D2D1_COLOR_F{ 1.0f, 0.34f, 0.30f, 1.0f } : glyphColor(false, hovered);
            const D2D1_COLOR_F* accent = toggle == ToggleKind::Fill          ? &fillWell
                                         : toggle == ToggleKind::WholeStroke ? &wholeX
                                                                             : nullptr;
            DrawIcon(context, icon, c, kChipIconDip, glyphColor(on, hovered), accent);
            break;
        }

        case ControlKind::SizeReadout: {
            wchar_t text[16]{};
            FormatSizeText(ActiveSizeDip(), text, std::size(text));
            DrawReadout(context, r, text, false, hovered, false);
            break;
        }

        case ControlKind::OpacityPill: {
            wchar_t text[16]{};
            FormatOpacityText(config_.highlighterOpacity, text, std::size(text));
            DrawReadout(context, r, text, true, hovered, pressed);
            break;
        }

        case ControlKind::SelectionReadout: {
            wchar_t text[24]{};
            FormatSelectionText(state_.selectedCount, text, std::size(text));
            DrawReadout(context, r, text, state_.selectedCount > 0, false, false);
            break;
        }

        case ControlKind::SelectionAction: {
            chrome(r, false, hovered, pressed);
            const D2D1_COLOR_F iconColor =
                IsControlInteractive(i) ? glyphColor(pressed, hovered) : WithAlpha(kIconIdle, kDisabledAlpha);
            DrawIcon(context, kSelectionIcons[std::min<size_t>(control.id, kSelectionActionCount - 1)], c,
                     kChipIconDip, iconColor, nullptr);
            break;
        }
        }
    }

    HRESULT hr = context->EndDraw();
    context->SetTextAntialiasMode(previousTextAa);
    // The D2D context is shared with FreezeCanvas: never leave it targeting us.
    context->SetTarget(nullptr);
    if (FAILED(hr)) {
        DebugLogHr(IsDeviceLostHr(hr) ? L"FloatingToolbox: EndDraw (device lost)" : L"FloatingToolbox: EndDraw", hr);
        return false;
    }

    if (!graphics_->PresentBitmapToDCompSurface(surface_.Get(), backBitmap_.Get(), swapWidth_, swapHeight_,
                                                commit, L"FloatingToolbox")) {
        return false;
    }
    ++presentCount_;
    return true;
}

// ============================================================================
// Hit testing & input
// ============================================================================

bool FloatingToolbox::IsToggleOn(ToggleKind toggle) const {
    switch (toggle) {
    case ToggleKind::Smoothing:
        return config_.smoothingEnabled;
    case ToggleKind::Dashed:
        return config_.shapeDashed;
    case ToggleKind::DoubleArrow:
        return config_.arrowDoubleHeaded;
    case ToggleKind::Fill:
        return config_.shapeFilled;
    case ToggleKind::Rounded:
        return config_.rectCornerRadiusDip > kRoundedCornerThresholdDip;
    case ToggleKind::WholeStroke:
        return config_.eraserWholeStroke;
    }
    return false;
}

float FloatingToolbox::ActiveSizeDip() const {
    return SizesForTool(config_, state_.tool)[SizeSlot(state_.size)];
}

bool FloatingToolbox::IsPointInPill(POINT clientPt) const {
    // Resting squircle bar in client coordinates.
    const float x = static_cast<float>(clientPt.x) + 0.5f;
    const float y = static_cast<float>(clientPt.y) + 0.5f - visualRestY_;
    if (!RectContains(pillRect_, x, y)) {
        return false;
    }
    if (pillGeometry_) {
        BOOL contains = FALSE;
        if (SUCCEEDED(pillGeometry_->FillContainsPoint(Pt(x, y), nullptr, &contains))) {
            return contains != FALSE;
        }
    }
    return true;
}

bool FloatingToolbox::IsControlInteractive(size_t index) const {
    if (index >= controlCount_) {
        return false;
    }
    const Control& control = controls_[index];
    if (control.kind == ControlKind::Action) {
        if (control.id == kActionUndo) {
            return state_.canUndo;
        }
        if (control.id == kActionRedo) {
            return state_.canRedo;
        }
        if (control.id == kActionClear) {
            return state_.canClear;
        }
    }
    if (control.kind == ControlKind::SelectionReadout) {
        return false; // display only: no hover, no click, no wheel
    }
    if (control.kind == ControlKind::SelectionAction) {
        switch (static_cast<SelectionActionKind>(control.id)) {
        case SelectionActionKind::Paste:
            return state_.hasClipboard;
        case SelectionActionKind::SelectAll:
            return state_.canClear;
        case SelectionActionKind::Duplicate:
        case SelectionActionKind::Copy:
        case SelectionActionKind::Delete:
        default:
            return state_.selectedCount > 0;
        }
    }
    return true;
}

bool FloatingToolbox::IsControlClickable(size_t index) const {
    // The size readout only listens to the wheel; everything else is a button.
    return IsControlInteractive(index) && controls_[index].kind != ControlKind::SizeReadout;
}

bool FloatingToolbox::IsWheelTarget(size_t index) const {
    if (!IsControlInteractive(index)) {
        return false;
    }
    const ControlKind kind = controls_[index].kind;
    return kind == ControlKind::Size || kind == ControlKind::SizeReadout || kind == ControlKind::OpacityPill;
}

int FloatingToolbox::HitTestControl(POINT clientPt) const {
    if (!visible_ || dismissing_ || !IsPointInPill(clientPt)) {
        return -1;
    }
    const float x = static_cast<float>(clientPt.x) + 0.5f;
    const float y = static_cast<float>(clientPt.y) + 0.5f - visualRestY_;
    for (size_t i = 0; i < controlCount_; ++i) {
        if (RectContains(controls_[i].rect, x, y)) {
            return IsControlInteractive(i) ? static_cast<int>(i) : -1;
        }
    }
    return -1;
}

// After Row 2 re-flows under a stationary cursor, re-derive the hover target
// so highlights never stick to a control that moved away.
void FloatingToolbox::RefreshHoverFromCursor() {
    if (!trackingMouse_ || !hwnd_ || !visible_ || dismissing_) {
        hoveredIndex_ = -1;
        return;
    }
    POINT pt{};
    if (!GetCursorPos(&pt) || !ScreenToClient(hwnd_, &pt)) {
        hoveredIndex_ = -1;
        return;
    }
    hoveredIndex_ = HitTestControl(pt);
    if (const auto cb = callbacks_.onCursorRefresh) {
        cb();
    } else if (hwnd_) {
        SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_),
                     MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    }
}

void FloatingToolbox::SetInteraction(int hovered, int pressed) {
    if (hovered == hoveredIndex_ && pressed == pressedIndex_) {
        return;
    }
    hoveredIndex_ = hovered;
    pressedIndex_ = pressed;
    if (visible_ && surface_) {
        Render();
    }
}

// Applies a Row 2 configuration edit: show it at once (one present), then let
// the app apply it live and persist it.
void FloatingToolbox::CommitConfig(const AppConfig& next) {
    if (SameVisualConfig(next, config_)) {
        return; // e.g. already clamped at a limit
    }
    config_ = next;
    if (visible_ && surface_) {
        Render();
    }
    // Copy both callbacks first: either may call Shutdown(), which clears callbacks_.
    const auto changed = callbacks_.onConfigChanged;
    const auto committed = callbacks_.onConfigCommitted;
    const AppConfig snapshot = config_;
    if (changed) {
        changed(snapshot);
    }
    if (committed) {
        committed(snapshot);
    }
}

bool FloatingToolbox::ApplyWheelSteps(size_t index, int steps, bool fast) {
    if (steps == 0 || !IsWheelTarget(index)) {
        return false;
    }
    const float multiplier = fast ? kWheelFastMultiplier : 1.0f;
    AppConfig next = config_;
    if (controls_[index].kind == ControlKind::OpacityPill) {
        const float raw = next.highlighterOpacity + static_cast<float>(steps) * kOpacityWheelStep * multiplier;
        next.highlighterOpacity = std::clamp(std::round(raw * 100.0f) / 100.0f, kOpacityMin, kOpacityMax);
    } else {
        // Size dots and readouts tune the active preset (state_.size) of the
        // array this tool draws with; limits mirror AppConfig::Sanitize().
        float step = kPenWheelStepDip;
        float lo = 1.5f;
        float hi = 28.0f;
        if (state_.tool == ToolType::Highlighter) {
            step = kWideWheelStepDip;
            lo = 8.0f;
            hi = 68.0f;
        } else if (state_.tool == ToolType::Eraser) {
            step = kWideWheelStepDip;
            lo = 10.0f;
            hi = 96.0f;
        }
        float& value = SizesForTool(next, state_.tool)[SizeSlot(state_.size)];
        const float raw = value + static_cast<float>(steps) * step * multiplier;
        value = std::clamp(std::round(raw * 2.0f) * 0.5f, lo, hi);
    }
    const bool changed = !SameVisualConfig(next, config_);
    CommitConfig(next);
    return changed;
}

void FloatingToolbox::ActivateControl(size_t index) {
    if (index >= controlCount_) {
        return;
    }
    const Control control = controls_[index];
    // Copy the callback first: it may call Shutdown(), which clears callbacks_.
    switch (control.kind) {
    case ControlKind::Tool:
        if (auto cb = callbacks_.onSelectTool) {
            cb(static_cast<ToolType>(control.id));
        }
        break;
    case ControlKind::Color:
        if (auto cb = callbacks_.onSelectColor) {
            cb(static_cast<int>(control.id));
        }
        break;
    case ControlKind::Size:
        if (auto cb = callbacks_.onSelectSize) {
            cb(static_cast<BrushSize>(control.id));
        }
        break;
    case ControlKind::Action: {
        std::function<void()> cb;
        switch (control.id) {
        case kActionUndo:
            cb = callbacks_.onUndo;
            break;
        case kActionRedo:
            cb = callbacks_.onRedo;
            break;
        case kActionClear:
            cb = callbacks_.onClear;
            break;
        case kActionSettings:
            cb = callbacks_.onToggleConfig;
            break;
        case kActionClose:
            cb = callbacks_.onClose;
            break;
        default:
            break;
        }
        if (cb) {
            cb();
        }
        break;
    }
    case ControlKind::Toggle: {
        AppConfig next = config_;
        switch (static_cast<ToggleKind>(control.id)) {
        case ToggleKind::Smoothing:
            next.smoothingEnabled = !next.smoothingEnabled;
            break;
        case ToggleKind::Dashed:
            next.shapeDashed = !next.shapeDashed;
            break;
        case ToggleKind::DoubleArrow:
            next.arrowDoubleHeaded = !next.arrowDoubleHeaded;
            break;
        case ToggleKind::Fill:
            next.shapeFilled = !next.shapeFilled;
            break;
        case ToggleKind::Rounded:
            next.rectCornerRadiusDip =
                next.rectCornerRadiusDip > kRoundedCornerThresholdDip ? 0.0f : kRoundedCornerOnDip;
            break;
        case ToggleKind::WholeStroke:
            next.eraserWholeStroke = !next.eraserWholeStroke;
            break;
        }
        CommitConfig(next);
        break;
    }
    case ControlKind::OpacityPill: {
        // Cycle 25% -> 35% -> 50% -> 65% -> 25%, from wherever the wheel left it.
        AppConfig next = config_;
        float target = kOpacityPresets[0];
        for (const float preset : kOpacityPresets) {
            if (preset > config_.highlighterOpacity + 0.005f) {
                target = preset;
                break;
            }
        }
        next.highlighterOpacity = target;
        CommitConfig(next);
        break;
    }
    case ControlKind::SelectionAction: {
        std::function<void()> cb;
        switch (static_cast<SelectionActionKind>(control.id)) {
        case SelectionActionKind::Duplicate:
            cb = callbacks_.onDuplicateSelection;
            break;
        case SelectionActionKind::Copy:
            cb = callbacks_.onCopySelection;
            break;
        case SelectionActionKind::Paste:
            cb = callbacks_.onPasteSelection;
            break;
        case SelectionActionKind::Delete:
            cb = callbacks_.onDeleteSelection;
            break;
        case SelectionActionKind::SelectAll:
            cb = callbacks_.onSelectAll;
            break;
        }
        if (cb) {
            cb();
        }
        break;
    }
    case ControlKind::SizeReadout:
    case ControlKind::SelectionReadout:
        break;
    }
}

LRESULT CALLBACK FloatingToolbox::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    FloatingToolbox* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* createStruct = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<FloatingToolbox*>(createStruct->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->hwnd_ = hwnd;
        }
    } else {
        self = reinterpret_cast<FloatingToolbox*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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

LRESULT FloatingToolbox::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case CursorManager::kWmTabletQuerySystemGestureStatus:
        return CursorManager::kTabletDisableGestures;

    case WM_POINTERACTIVATE:
        return PA_NOACTIVATE;

    case WM_POINTERENTER:
    case WM_POINTERUPDATE:
    case WM_POINTERDOWN:
    case WM_POINTERUP: {
        const auto onPenHoldUpdate = callbacks_.onPenHoldUpdate;
        if (onPenHoldUpdate || callbacks_.sharedPenBarrelDown != nullptr) {
            const UINT32 pointerId = GET_POINTERID_WPARAM(wParam);
            POINTER_INPUT_TYPE pointerType = PT_POINTER;
            if (GetPointerType(pointerId, &pointerType) && pointerType == PT_PEN) {
                POINTER_PEN_INFO penInfo{};
                if (GetPointerPenInfo(pointerId, &penInfo)) {
                    const bool barrelNow = CursorManager::IsPenBarrelDown(penInfo);
                    if (callbacks_.sharedPenBarrelDown != nullptr) {
                        *callbacks_.sharedPenBarrelDown = barrelNow;
                    }
                    if (onPenHoldUpdate &&
                        onPenHoldUpdate(penInfo.pointerInfo.ptPixelLocation, barrelNow)) {
                        return 0;
                    }
                }
            }
        }
        break;
    }

    case WM_MOUSEACTIVATE:
        // Never take activation: a click must not steal focus from (or
        // minimize) a borderless fullscreen game.
        return MA_NOACTIVATE;

    case WM_NCHITTEST: {
        if (!visible_ || dismissing_) {
            return HTTRANSPARENT;
        }
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(hwnd_, &pt);
        // Clicks on the transparent margin fall through to the canvas below.
        return IsPointInPill(pt) ? HTCLIENT : HTTRANSPARENT;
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
            int hit = pressedIndex_;
            if (hit < 0) {
                POINT pt{};
                if (GetCursorPos(&pt) && ScreenToClient(hwnd_, &pt)) {
                    hit = HitTestControl(pt);
                }
            }
            const bool overButton = hit >= 0 && IsControlClickable(static_cast<size_t>(hit));
            SetCursor(overButton ? CursorManager::Hand() : CursorManager::Arrow());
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
        const int hit = HitTestControl(pt);
        if (hit != hoveredIndex_) {
            wheelAccum_ = 0;
            SetInteraction(hit, pressedIndex_);
        }
        return 0;
    }

    case WM_POINTERLEAVE: {
        const auto onPenHoldLeave = callbacks_.onPenHoldLeave;
        if (onPenHoldLeave || callbacks_.sharedPenBarrelDown != nullptr) {
            const UINT32 pointerId = GET_POINTERID_WPARAM(wParam);
            POINTER_INPUT_TYPE pointerType = PT_POINTER;
            if (GetPointerType(pointerId, &pointerType) && pointerType == PT_PEN &&
                IS_POINTER_INRANGE_WPARAM(wParam) == 0) {
                if (callbacks_.sharedPenBarrelDown != nullptr) {
                    *callbacks_.sharedPenBarrelDown = false;
                }
                if (onPenHoldLeave && onPenHoldLeave()) {
                    return 0;
                }
            }
        }
        // A pen lifted out of range over the dock leaves the OS cursor here,
        // so no WM_MOUSELEAVE follows until it reappears elsewhere.
        if (pressedIndex_ < 0) {
            wheelAccum_ = 0;
            SetInteraction(-1, -1);
        }
        break; // DefWindowProc still handles the pointer message
    }

    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        wheelAccum_ = 0;
        if (pressedIndex_ < 0) {
            SetInteraction(-1, -1);
        }
        return 0;

    case WM_MOUSEWHEEL: {
        // Delivered here when Windows routes wheel input to the window under
        // the cursor (the default "scroll inactive windows" behaviour).
        if (!visible_ || dismissing_) {
            return 0;
        }
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) }; // screen coordinates
        ScreenToClient(hwnd_, &pt);
        const int hit = HitTestControl(pt);
        if (hit < 0 || !IsWheelTarget(static_cast<size_t>(hit))) {
            wheelAccum_ = 0;
            SetInteraction(hit, pressedIndex_);
            return 0;
        }
        bool hoverMoved = false;
        if (hit != hoveredIndex_) {
            wheelAccum_ = 0;
            hoveredIndex_ = hit; // the wheel edit below (or the fallback) renders it
            hoverMoved = true;
        }
        // High-resolution wheels report fractions of a notch; act per notch.
        wheelAccum_ += GET_WHEEL_DELTA_WPARAM(wParam);
        const int steps = wheelAccum_ / WHEEL_DELTA;
        wheelAccum_ -= steps * WHEEL_DELTA;
        const bool fast = (GET_KEYSTATE_WPARAM(wParam) & MK_SHIFT) != 0;
        if (!ApplyWheelSteps(static_cast<size_t>(hit), steps, fast) && hoverMoved && visible_ && surface_) {
            Render(); // hover moved without a value change (or at a limit)
        }
        return 0;
    }

    case WM_LBUTTONDOWN: {
        if (dismissing_) {
            return 0;
        }
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        const int hit = HitTestControl(pt);
        if (hit >= 0 && IsControlClickable(static_cast<size_t>(hit))) {
            SetCapture(hwnd_);
            SetInteraction(hit, hit);
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        const int pressed = pressedIndex_;
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        const int hit = HitTestControl(pt);

        // Clear pressed before releasing capture so WM_CAPTURECHANGED is a no-op.
        pressedIndex_ = -1;
        if (GetCapture() == hwnd_) {
            ReleaseCapture();
        }
        const bool changed = pressed >= 0 || hit != hoveredIndex_;
        hoveredIndex_ = hit;

        // Standard button semantics: fire only when released over the same
        // (still interactive) button that was pressed. Run the callback first
        // so state/config updates coalesce into a single Render() pass.
        const bool activate = pressed >= 0 && pressed == hit && !dismissing_;
        const uint64_t presentsBefore = presentCount_;
        if (activate) {
            ActivateControl(static_cast<size_t>(pressed));
        }
        if (changed && presentCount_ == presentsBefore && visible_ && !dismissing_ && surface_) {
            Render();
        }
        if (const auto cb = callbacks_.onCursorRefresh) {
            cb();
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (pressedIndex_ >= 0) {
            SetInteraction(hoveredIndex_, -1);
        }
        return 0;

    case WM_TIMER:
        if (wParam == kExitTimerId) {
            KillTimer(hwnd_, kExitTimerId);
            FinishDismiss();
            return 0;
        }
        break;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
        // Content comes exclusively from explicit presents; never redraw here.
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
