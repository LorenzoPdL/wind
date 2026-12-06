#include "RadialMenu.h"

#include "CursorManager.h"

#include <windowsx.h>

#include <d2d1effects.h>
#include <dwrite_3.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <initializer_list>
#include <iterator>
#include <utility>
#include <vector>

#include "../graphics/GraphicsDevice.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "dwrite.lib")

namespace wind {

namespace {

constexpr wchar_t kWindowClassName[] = L"WindRadialMenuClass";
constexpr wchar_t kWindowTitle[] = L"Wind Radial Menu";

constexpr UINT_PTR kExitTimerId = 1;
constexpr double kEnterSeconds = 0.125;
constexpr double kExitSeconds = 0.110;
constexpr UINT kExitTimerSlackMs = 15;
constexpr float kEnterFromScale = 0.86f;
constexpr float kExitToScale = 0.90f;

constexpr float kPi = 3.14159265358979f;
constexpr float kDegToRad = kPi / 180.0f;

// Layout constants in DIPs (multiplied by the monitor scale). The disc is
// centred on the window's centre column; the shadow apron is asymmetric
// because the elevation shadow falls downward.
constexpr float kOuterRadiusDip = 112.0f;
constexpr float kShadowPadSideDip = 22.0f;
constexpr float kShadowPadTopDip = 16.0f;
constexpr float kShadowPadBottomDip = 28.0f; // >= 3 * 6.5 + 4 ambient extent
constexpr float kScreenMarginDip = 12.0f;

// Zones.
constexpr float kHubRadiusDip = 30.0f;        // r <= 30: hub
constexpr float kInnerRingOuterDip = 64.0f;   // 30 < r <= 64: colours + sizes
constexpr float kHubHairlineDip = 30.0f;
constexpr float kRingHairlineDip = 64.0f;
constexpr float kDividerInnerDip = 65.0f;
constexpr float kDividerOuterDip = 111.0f;

// Outer ring: 8 tool wedges, Pen centred at the top, clockwise.
constexpr float kWedgeDeg = 360.0f / 8.0f;
constexpr float kFirstWedgeDeg = -90.0f;
constexpr float kIconRadiusDip = 88.0f;
constexpr float kIconDip = 18.0f;
constexpr float kIconGrid = 24.0f;
constexpr float kIconStrokeGrid = 1.55f;
// Rounded selection plate inside each wedge (2 DIP gutter to every edge).
constexpr float kPlateInnerDip = 66.0f;
constexpr float kPlateOuterDip = 110.0f;
constexpr float kPlateSideInsetDip = 1.75f;
constexpr float kPlateCornerDip = 6.0f;

// Inner ring: 6 swatches over the top (40 deg apart, symmetric around -90)
// and S / M / L chips across the bottom (44 deg apart, symmetric around +90),
// leaving a 36 deg gap on each side.
constexpr float kInnerItemRadiusDip = 47.5f;
constexpr float kFirstSwatchDeg = -190.0f;
constexpr float kSwatchStepDeg = 40.0f;
constexpr float kFirstSizeDeg = 134.0f; // Small (left); Medium +90, Large +46
constexpr float kSizeStepDeg = -44.0f;
constexpr float kGapTickDeg[2] = { 28.0f, 152.0f };
constexpr float kGapTickInnerDip = 44.5f;
constexpr float kGapTickOuterDip = 50.5f;
constexpr float kSwatchDiameterDip = 15.0f;
constexpr float kSwatchRingGapDip = 1.75f;
constexpr float kSwatchRingDip = 1.5f;
constexpr float kSwatchHoverGrowDip = 0.75f;
constexpr float kSizeChipDiameterDip = 23.0f;
constexpr float kSizeGlyphMaxDip = 17.0f;
constexpr float kEraserRingStrokeDip = 1.35f;

// Hub readout.
constexpr float kPrimaryFontDip = 11.0f;
constexpr float kSecondaryFontDip = 10.0f;
constexpr float kPrimaryCenterOffsetDip = -6.0f;
constexpr float kSecondaryCenterOffsetDip = 7.5f;
constexpr float kTextLineHeightDip = 15.0f;
constexpr float kTextMaxWidthDip = 52.0f;

// Wheel (same rules as the FloatingToolbox Row 2 size controls).
constexpr float kPenWheelStepDip = 0.5f;
constexpr float kWideWheelStepDip = 2.0f;
constexpr float kWheelFastMultiplier = 5.0f;

// Airy layered elevation shadow (baked once per Show()).
constexpr float kAmbientShadowSigmaDip = 6.5f;
constexpr float kAmbientShadowDropDip = 4.0f;
constexpr float kAmbientShadowAlpha = 0.15f;
constexpr float kKeyShadowSigmaDip = 1.8f;
constexpr float kKeyShadowDropDip = 1.5f;
constexpr float kKeyShadowAlpha = 0.08f;
constexpr float kContactShadowSigmaDip = 0.5f;
constexpr float kContactShadowDropDip = 0.75f;
constexpr float kContactShadowAlpha = 0.07f;

// Frosted vibrancy backdrop (baked once per Show()).
constexpr float kBackdropBlurSigmaDip = 12.0f;
constexpr float kBackdropSaturation = 1.25f;

// Frost micro-grain tile (identical to the toolbox's).
constexpr UINT kGrainTilePx = 64;
constexpr float kGrainAlpha = 0.022f;
constexpr float kGrainLuminanceSpan = 0.68f;

// Palette: quiet smoked graphite glass + white vibrancy.
constexpr D2D1_COLOR_F kGlassTop{ 0.085f, 0.090f, 0.105f, 0.64f };
constexpr D2D1_COLOR_F kGlassBottom{ 0.062f, 0.066f, 0.080f, 0.72f };
constexpr float kGlassOpaqueTopAlpha = 0.85f;
constexpr float kGlassOpaqueBottomAlpha = 0.91f;
constexpr D2D1_COLOR_F kKeyline{ 0.0f, 0.0f, 0.0f, 0.14f };
constexpr D2D1_COLOR_F kWedgeDivider{ 1.0f, 1.0f, 1.0f, 0.055f };
constexpr D2D1_COLOR_F kRingHairline{ 1.0f, 1.0f, 1.0f, 0.065f };
constexpr D2D1_COLOR_F kGapTick{ 1.0f, 1.0f, 1.0f, 0.075f };
constexpr D2D1_COLOR_F kHubWell{ 0.0f, 0.0f, 0.0f, 0.18f };
constexpr D2D1_COLOR_F kHubHairline{ 1.0f, 1.0f, 1.0f, 0.07f };
constexpr D2D1_COLOR_F kHubHoverWash{ 1.0f, 1.0f, 1.0f, 0.07f };
constexpr D2D1_COLOR_F kHubPressedWash{ 1.0f, 1.0f, 1.0f, 0.11f };
constexpr D2D1_COLOR_F kPrimaryText{ 1.0f, 1.0f, 1.0f, 0.92f };
constexpr D2D1_COLOR_F kSecondaryText{ 1.0f, 1.0f, 1.0f, 0.56f };
constexpr float kActiveFillAlpha = 0.13f;
constexpr float kActiveHoverFillAlpha = 0.17f;
constexpr float kHoverFillAlpha = 0.09f;
constexpr float kPressedFillAlpha = 0.15f;
constexpr D2D1_COLOR_F kChipShadow{ 0.0f, 0.0f, 0.0f, 0.08f };
constexpr D2D1_COLOR_F kIconIdle{ 1.0f, 1.0f, 1.0f, 0.84f };
constexpr D2D1_COLOR_F kIconHover{ 1.0f, 1.0f, 1.0f, 0.96f };
constexpr D2D1_COLOR_F kIconActive{ 1.0f, 1.0f, 1.0f, 1.0f };
constexpr D2D1_COLOR_F kSwatchRing{ 1.0f, 1.0f, 1.0f, 1.0f };
constexpr D2D1_COLOR_F kSwatchRim{ 1.0f, 1.0f, 1.0f, 0.12f };
constexpr D2D1_COLOR_F kSwatchEdge{ 0.0f, 0.0f, 0.0f, 0.24f };

// Icon ids follow ToolType.
constexpr size_t kIconPen = 0;
constexpr size_t kIconHighlighter = 1;
constexpr size_t kIconLine = 2;
constexpr size_t kIconArrow = 3;
constexpr size_t kIconRectangle = 4;
constexpr size_t kIconEllipse = 5;
constexpr size_t kIconEraser = 6;
constexpr size_t kIconLasso = 7;
static_assert(kIconPen + static_cast<size_t>(ToolType::Lasso) == kIconLasso);

constexpr const wchar_t* kToolNames[] = {
    L"Pen", L"Highlighter", L"Line", L"Arrow", L"Rectangle", L"Ellipse", L"Eraser", L"Lasso",
};
constexpr const wchar_t* kSizeNames[] = { L"Small", L"Medium", L"Large" };
// Names for the untouched default palette; edited swatches read as hex.
constexpr const wchar_t* kDefaultColorNames[] = { L"Red", L"Cyan", L"Yellow", L"Green", L"White", L"Orange" };
static_assert(std::size(kToolNames) == kToolTypeCount);
static_assert(std::size(kDefaultColorNames) == kColorPaletteCount);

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

bool SameColor(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) {
    constexpr float kEps = 0.0005f;
    return std::fabs(a.r - b.r) < kEps && std::fabs(a.g - b.g) < kEps && std::fabs(a.b - b.b) < kEps &&
           std::fabs(a.a - b.a) < kEps;
}

bool SameMonitor(const MonitorInfo& a, const MonitorInfo& b) {
    return a.handle == b.handle && a.dpiX == b.dpiX && a.dpiY == b.dpiY &&
           EqualRect(&a.bounds, &b.bounds) != FALSE;
}

// Only the ToolState fields the menu draws (the hub shows the Lasso selection count).
bool SameVisualState(const ToolState& a, const ToolState& b) {
    return a.tool == b.tool && a.colorIndex == b.colorIndex && a.size == b.size &&
           a.selectedCount == b.selectedCount;
}

// Only the AppConfig fields the menu draws (palette + size presets).
bool SameVisualConfig(const AppConfig& a, const AppConfig& b) {
    for (size_t i = 0; i < kColorPaletteCount; ++i) {
        if (!SameColor(a.palette[i], b.palette[i])) {
            return false;
        }
    }
    for (size_t i = 0; i < 3; ++i) {
        if (!FloatNearlyEqual(a.penSizesDip[i], b.penSizesDip[i]) ||
            !FloatNearlyEqual(a.highlighterSizesDip[i], b.highlighterSizesDip[i]) ||
            !FloatNearlyEqual(a.eraserSizesDip[i], b.eraserSizesDip[i])) {
            return false;
        }
    }
    return true;
}

size_t SizeSlot(BrushSize size) {
    return static_cast<size_t>(std::clamp(static_cast<int>(size), 0, 2));
}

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

// Live glyph diameter (DIP) for a size preset (FloatingToolbox's curve,
// capped to fit the smaller 23 DIP chip).
float SizeGlyphDip(ToolType tool, float sizeDip) {
    float d = 0.0f;
    switch (tool) {
    case ToolType::Highlighter:
        d = std::clamp(sizeDip * 0.30f, 4.0f, 16.0f);
        break;
    case ToolType::Eraser:
        d = std::clamp(4.0f + sizeDip * 0.22f, 8.0f, 22.0f);
        break;
    default:
        d = std::clamp(1.5f + sizeDip * 0.80f, 3.0f, 16.0f);
        break;
    }
    return std::min(d, kSizeGlyphMaxDip);
}

void FormatSelectionText(size_t selected, wchar_t* buffer, size_t count) {
    if (selected == 0) {
        swprintf_s(buffer, count, L"Select");
    } else {
        swprintf_s(buffer, count, selected == 1 ? L"%zu item" : L"%zu items", selected);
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

// Signed smallest difference a - b in degrees, in (-180, 180].
float AngleDelta(float a, float b) {
    float d = std::fmod(a - b, 360.0f);
    if (d > 180.0f) {
        d -= 360.0f;
    } else if (d <= -180.0f) {
        d += 360.0f;
    }
    return d;
}

float SwatchAngle(size_t index) {
    return kFirstSwatchDeg + kSwatchStepDeg * static_cast<float>(index);
}

float SizeAngle(size_t index) {
    return kFirstSizeDeg + kSizeStepDeg * static_cast<float>(index);
}

float WedgeAngle(size_t index) {
    return kFirstWedgeDeg + kWedgeDeg * static_cast<float>(index);
}

bool CreateTargetBitmap(ID2D1DeviceContext* context, UINT width, UINT height, ComPtr<ID2D1Bitmap1>& out) {
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    const HRESULT hr = context->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0, &props, &out);
    if (FAILED(hr)) {
        DebugLogHr(L"RadialMenu: CreateBitmap (baked layer)", hr);
        out.Reset();
        return false;
    }
    return true;
}

// --- Geometry construction ---------------------------------------------------

template <typename Fn>
ComPtr<ID2D1Geometry> BuildPath(ID2D1Factory* factory, Fn&& build) {
    ComPtr<ID2D1PathGeometry> path;
    HRESULT hr = factory->CreatePathGeometry(&path);
    if (FAILED(hr)) {
        DebugLogHr(L"RadialMenu: CreatePathGeometry", hr);
        return nullptr;
    }
    ComPtr<ID2D1GeometrySink> sink;
    hr = path->Open(&sink);
    if (FAILED(hr)) {
        DebugLogHr(L"RadialMenu: ID2D1PathGeometry::Open", hr);
        return nullptr;
    }
    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    build(sink.Get());
    hr = sink->Close();
    if (FAILED(hr)) {
        DebugLogHr(L"RadialMenu: ID2D1GeometrySink::Close", hr);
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

// Annular-sector selection plate with soft rounded corners, in pixels.
// The side edges run parallel to the wedge's radial dividers at `sideInset`,
// so the gutter between neighbouring plates is constant along its length.
// The corners are rounded by building the plate inset by `corner` and
// growing it back with a round-joined Widen() unioned onto itself.
ComPtr<ID2D1Geometry> BuildRoundedSector(ID2D1Factory* factory, ID2D1StrokeStyle* roundStroke, D2D1_POINT_2F c,
                                         float centerDeg, float halfSpanDeg, float rIn, float rOut,
                                         float sideInset, float corner) {
    corner = std::max(0.0f, corner);
    const float ri = rIn + corner;
    const float ro = rOut - corner;
    const float d = sideInset + corner;
    if (ro <= ri || d >= ri) {
        return nullptr;
    }
    const float a0 = (centerDeg - halfSpanDeg) * kDegToRad;
    const float a1 = (centerDeg + halfSpanDeg) * kDegToRad;
    // Inward normals of the two side edges.
    const D2D1_POINT_2F u0 = Pt(std::cos(a0), std::sin(a0));
    const D2D1_POINT_2F u1 = Pt(std::cos(a1), std::sin(a1));
    const D2D1_POINT_2F n0 = Pt(-u0.y, u0.x);
    const D2D1_POINT_2F n1 = Pt(u1.y, -u1.x);
    const auto onEdge = [&](D2D1_POINT_2F u, D2D1_POINT_2F n, float radius) {
        const float t = std::sqrt(std::max(0.0f, radius * radius - d * d));
        return Pt(c.x + t * u.x + d * n.x, c.y + t * u.y + d * n.y);
    };

    ComPtr<ID2D1Geometry> core = BuildPath(factory, [&](ID2D1GeometrySink* sink) {
        sink->BeginFigure(onEdge(u0, n0, ri), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(onEdge(u0, n0, ro));
        sink->AddArc(D2D1::ArcSegment(onEdge(u1, n1, ro), D2D1::SizeF(ro, ro), 0.0f,
                                      D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(onEdge(u1, n1, ri));
        sink->AddArc(D2D1::ArcSegment(onEdge(u0, n0, ri), D2D1::SizeF(ri, ri), 0.0f,
                                      D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    });
    if (!core || corner <= 0.0f || !roundStroke) {
        return core;
    }

    constexpr float kTolerance = 0.05f;
    ComPtr<ID2D1PathGeometry> widened;
    ComPtr<ID2D1PathGeometry> rounded;
    ComPtr<ID2D1GeometrySink> sink;
    HRESULT hr = factory->CreatePathGeometry(&widened);
    if (SUCCEEDED(hr)) {
        hr = widened->Open(&sink);
    }
    if (SUCCEEDED(hr)) {
        hr = core->Widen(2.0f * corner, roundStroke, nullptr, kTolerance, sink.Get());
    }
    if (SUCCEEDED(hr)) {
        hr = sink->Close();
    }
    sink.Reset();
    if (SUCCEEDED(hr)) {
        hr = factory->CreatePathGeometry(&rounded);
    }
    if (SUCCEEDED(hr)) {
        hr = rounded->Open(&sink);
    }
    if (SUCCEEDED(hr)) {
        hr = core->CombineWithGeometry(widened.Get(), D2D1_COMBINE_MODE_UNION, nullptr, kTolerance, sink.Get());
    }
    if (SUCCEEDED(hr)) {
        hr = sink->Close();
    }
    if (FAILED(hr)) {
        DebugLogHr(L"RadialMenu: round wedge plate", hr);
        return core; // square-cornered plate still works
    }
    ComPtr<ID2D1Geometry> result;
    rounded.As(&result);
    return result;
}

} // namespace

// ============================================================================
// Lifetime
// ============================================================================

RadialMenu::~RadialMenu() {
    Shutdown();
}

bool RadialMenu::Initialize(HINSTANCE hInstance, GraphicsDevice* graphics, RadialMenuCallbacks callbacks) {
    if (!graphics) {
        DebugLog(L"RadialMenu: Initialize requires a non-null GraphicsDevice.");
        return false;
    }

    hInstance_ = hInstance;
    graphics_ = graphics;
    callbacks_ = std::move(callbacks);

    // DirectWrite renders only the hub readout; without it the menu still
    // works (the hub just stays blank), so failure is not fatal.
    if (!dwriteFactory_) {
        const HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                               reinterpret_cast<IUnknown**>(dwriteFactory_.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            DebugLogHr(L"RadialMenu: DWriteCreateFactory", hr);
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

void RadialMenu::Shutdown() {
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
    primaryFormat_.Reset();
    secondaryFormat_.Reset();
    tabularTypography_.Reset();
    dwriteFactory_.Reset();
    callbacks_ = RadialMenuCallbacks{};
    graphics_ = nullptr;
    hInstance_ = nullptr;
}

bool RadialMenu::EnsureWindow() {
    if (hwnd_ && IsWindow(hwnd_)) {
        return true;
    }
    hwnd_ = nullptr;

    if (!classRegistered_) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = 0; // no CS_DBLCLKS: a fast second click is just another click
        wc.lpfnWndProc = &RadialMenu::WndProc;
        wc.hInstance = hInstance_;
        wc.hCursor = nullptr; // WM_SETCURSOR owns cursor selection via live hit-test
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kWindowClassName;

        if (RegisterClassExW(&wc)) {
            classRegistered_ = true;
        } else if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            DebugLogHr(L"RadialMenu: RegisterClassExW", HRESULT_FROM_WIN32(GetLastError()));
            return false;
        }
    }

    const HWND hwnd = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP,
        kWindowClassName, kWindowTitle, WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, hInstance_, this);
    if (!hwnd) {
        DebugLogHr(L"RadialMenu: CreateWindowExW", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    hwnd_ = hwnd;
    CursorManager::DisableWindowsInkFeedback(hwnd_);

    // Before the window is ever shown: OBS Display Capture and Window Capture
    // both omit this window, while it stays visible on the physical monitor.
    captureAffinity_.Apply(hwnd_, config_.showUiInCapture, L"RadialMenu");
    return true;
}

// The eight tool icons, geometry-identical to FloatingToolbox's 24x24 grid
// (SF Symbols-style 1.55-unit round-cap strokes, ink-tinted Pen nib and
// Highlighter underline).
bool RadialMenu::CreateIconGeometries() {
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
        DebugLogHr(L"RadialMenu: CreateStrokeStyle", styleHr);
        return false;
    }

    // Pen (pencil.tip).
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

    // Arrow (arrow.up.right).
    icons_[kIconArrow].stroke = BuildPath(factory, [](ID2D1GeometrySink* sink) {
        AddPolyline(sink, { Pt(5.5f, 18.5f), Pt(18.0f, 6.0f) }, false);
        AddPolyline(sink, { Pt(8.5f, 5.5f), Pt(18.5f, 5.5f), Pt(18.5f, 15.5f) }, false);
    });

    // Rectangle (rectangle).
    {
        ComPtr<ID2D1RoundedRectangleGeometry> rounded;
        const HRESULT hr = factory->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(D2D1::RectF(3.5f, 6.0f, 20.5f, 18.0f), 3.0f, 3.0f), &rounded);
        if (FAILED(hr)) {
            DebugLogHr(L"RadialMenu: CreateRoundedRectangleGeometry", hr);
            return false;
        }
        rounded.As(&icons_[kIconRectangle].stroke);
    }

    // Ellipse (circle).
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

    for (const auto& icon : icons_) {
        if (!icon.stroke) {
            DebugLog(L"RadialMenu: failed to build icon geometry.");
            return false;
        }
    }
    iconFactory_ = factory;
    return true;
}

// ============================================================================
// Show / Dismiss / Hide
// ============================================================================

bool RadialMenu::Show(const MonitorInfo& monitor,
                      POINT anchorScreenPt,
                      const ToolState& state,
                      const AppConfig& config,
                      ID2D1Bitmap1* backdropBitmap,
                      bool holdToFlick) {
    return Show(monitor, anchorScreenPt, state, config, backdropBitmap,
                holdToFlick ? RadialTrigger::Mouse(MouseBindButton::Right) : RadialTrigger::TapOnly());
}

bool RadialMenu::Show(const MonitorInfo& monitor,
                      POINT anchorScreenPt,
                      const ToolState& state,
                      const AppConfig& config,
                      ID2D1Bitmap1* backdropBitmap,
                      RadialTrigger trigger) {
    if (!graphics_ || !graphics_->IsInitialized()) {
        DebugLog(L"RadialMenu: Show without an initialized GraphicsDevice.");
        return false;
    }
    if (!monitor.IsValid()) {
        DebugLog(L"RadialMenu: Show with an invalid monitor.");
        return false;
    }
    // Resources from before a device recovery belong to the old factory /
    // device and must not be reused.
    const bool sameDevice = iconFactory_ && iconFactory_.Get() == graphics_->GetD2DFactory();
    if (!EnsureWindow() || !CreateIconGeometries()) {
        return false;
    }

    // A previous hold (or a left press) must not leak into this activation.
    holdTracking_ = false;
    holdTrigger_ = RadialTrigger::TapOnly();
    penInRange_ = false;
    penTrackingActive_ = false;
    activePenId_ = 0;
    lastPenScreenPt_ = anchorScreenPt;
    if (GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    KillTimer(hwnd_, kExitTimerId);

    state_ = state;
    config_ = config;
    for (D2D1_COLOR_F& c : config_.palette) {
        c.a = 1.0f; // swatches are always solid wells
    }
    hovered_ = Hit{};
    pressed_ = Hit{};
    wheelAccum_ = 0;

    if (visible_ && surface_ && sameDevice && SameMonitor(monitor, monitor_)) {
        // Already up (or fading out) on this monitor: keep the swap chain,
        // restart the entrance first (its first frame is fully transparent,
        // so moving the window cannot flash the old position), then move,
        // re-sample the glass at the new spot and present once.
        dismissing_ = false;
        CursorManager::SetWindowClickThrough(hwnd_, false);
        PlaceAt(anchorScreenPt);
        if (!StartMotion(kEnterFromScale, 1.0f, 0.0f, 1.0f, kEnterSeconds, true)) {
            HideImmediate();
            return false;
        }
        SetWindowPos(hwnd_, HWND_TOPMOST, windowX_, windowY_, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        backdropBitmap_.Reset();
        if (backdropBitmap) {
            BakeBackdrop(backdropBitmap);
        }
        Render();
    } else {
        // Different monitor, recovered device or stale resources: start over.
        const ToolState keepState = state_;
        const AppConfig keepConfig = config_;
        HideImmediate();
        state_ = keepState;
        config_ = keepConfig;

        monitor_ = monitor;
        presentCount_ = 0;
        ComputeLayout(monitor);
        PlaceAt(anchorScreenPt);
        SetWindowPos(hwnd_, HWND_TOPMOST, windowX_, windowY_, static_cast<int>(swapWidth_),
                     static_cast<int>(swapHeight_), SWP_NOACTIVATE);

        // Bake the activation-scoped glass (shadow + frosted backdrop; both
        // optional), present the single initial frame, then commit the tree
        // with the entrance (it starts at opacity 0, so revealing the window
        // cannot flash).
        if (!AllocateResources()) {
            ReleaseResources();
            graphics_->TrimMemory();
            return false;
        }
        if (backdropBitmap) {
            BakeBackdrop(backdropBitmap);
        }
        if (!Render(false) || !StartMotion(kEnterFromScale, 1.0f, 0.0f, 1.0f, kEnterSeconds, true)) {
            ReleaseResources();
            graphics_->TrimMemory();
            return false;
        }
        visible_ = true;
        dismissing_ = false;
        CursorManager::SetWindowClickThrough(hwnd_, false);
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    if (trigger.IsHold()) {
        // The trigger button, key, or pen barrel is still down: route moves and
        // release here, wherever the cursor flicks to. SetCapture does not
        // capture WM_POINTER* and can fire spurious WM_CAPTURECHANGED on pen
        // contact, so PenBarrel tracks via native pointer forwarding instead.
        if (trigger.kind == RadialTrigger::Kind::PenBarrel) {
            penInRange_ = true;
            BarrelDown() = true;
            penTrackingActive_ = true;
            lastPenScreenPt_ = anchorScreenPt;
        } else {
            SetCapture(hwnd_);
        }
        holdTracking_ = true;
        holdTrigger_ = trigger;
    }
    if (const auto cb = callbacks_.onCursorRefresh) {
        cb();
    } else if (hwnd_) {
        SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_),
                     MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    }
    return true;
}

bool RadialMenu::NotifyTriggerKeyUp(UINT vk) {
    if (!visible_ || dismissing_ || !holdTracking_ ||
        holdTrigger_.kind != RadialTrigger::Kind::Key || holdTrigger_.code != vk) {
        return false;
    }
    POINT pt{};
    if (hwnd_ && penTrackingActive_) {
        pt = lastPenScreenPt_;
        if (ScreenToClient(hwnd_, &pt)) {
            FinishHoldRelease(pt);
            return true;
        }
    }
    if (hwnd_ && GetCursorPos(&pt) && ScreenToClient(hwnd_, &pt)) {
        FinishHoldRelease(pt);
    } else {
        Dismiss();
    }
    return true;
}

bool RadialMenu::IsHoldTracking() const noexcept {
    return visible_ && !dismissing_ && holdTracking_;
}

bool RadialMenu::IsPenHoldActive() const noexcept {
    return visible_ && !dismissing_ && holdTracking_ &&
           holdTrigger_.kind == RadialTrigger::Kind::PenBarrel;
}

bool RadialMenu::NotifyPenPointerUpdate(POINT screenPt, bool barrelDown) {
    if (!IsHoldTracking() || !hwnd_) {
        return false;
    }
    lastPenScreenPt_ = screenPt;
    penTrackingActive_ = true;
    BarrelDown() = barrelDown;
    POINT clientPt = screenPt;
    ScreenToClient(hwnd_, &clientPt);
    if (holdTrigger_.kind == RadialTrigger::Kind::PenBarrel) {
        if (!barrelDown) {
            CursorManager::StylusTrace(L"Radial NotifyUpdate -> release at (%ld,%ld)",
                                       screenPt.x, screenPt.y);
            FinishHoldRelease(clientPt);
            return true;
        }
    } else if (!IsHoldTriggerStillDown()) {
        FinishHoldRelease(clientPt);
        return true;
    }
    const Hit hit = HitTest(clientPt, true);
    if (!(hit == hovered_)) {
        wheelAccum_ = 0;
        SetInteraction(hit, pressed_);
    }
    return true;
}

bool RadialMenu::NotifyPenPointerLeave() {
    if (!IsPenHoldActive() || !hwnd_) {
        return false;
    }
    CursorManager::StylusTrace(L"Radial NotifyLeave -> release at (%ld,%ld)",
                               lastPenScreenPt_.x, lastPenScreenPt_.y);
    POINT clientPt = lastPenScreenPt_;
    ScreenToClient(hwnd_, &clientPt);
    FinishHoldRelease(clientPt);
    return true;
}

void RadialMenu::SetSharedPenBarrelState(bool* sharedBarrelDown) noexcept {
    sharedPenBarrelDown_ = sharedBarrelDown;
}

bool RadialMenu::IsHoldTriggerStillDown() const {
    if (holdTrigger_.kind == RadialTrigger::Kind::MouseButton) {
        int vk = 0;
        switch (static_cast<MouseBindButton>(holdTrigger_.code)) {
        case MouseBindButton::Right:
            vk = GetSystemMetrics(SM_SWAPBUTTON) ? VK_LBUTTON : VK_RBUTTON;
            break;
        case MouseBindButton::Middle:
            vk = VK_MBUTTON;
            break;
        case MouseBindButton::XButton1:
            vk = VK_XBUTTON1;
            break;
        case MouseBindButton::XButton2:
            vk = VK_XBUTTON2;
            break;
        default:
            return false;
        }
        return (GetAsyncKeyState(vk) & 0x8000) != 0;
    }
    if (holdTrigger_.kind == RadialTrigger::Kind::Key && holdTrigger_.code != 0) {
        return (GetAsyncKeyState(static_cast<int>(holdTrigger_.code)) & 0x8000) != 0;
    }
    return false;
}

void RadialMenu::Dismiss() {
    if (!visible_ || dismissing_) {
        return;
    }
    if (!hwnd_ || !surface_) {
        HideImmediate();
        return;
    }

    // Clear the hold first so the WM_CAPTURECHANGED from ReleaseCapture is a no-op.
    // Do NOT clear BarrelDown() here: if the user dismissed via barrel press,
    // the button is still physically held and must not re-open on the canvas.
    holdTracking_ = false;
    holdTrigger_ = RadialTrigger::TapOnly();
    penInRange_ = false;
    penTrackingActive_ = false;
    activePenId_ = 0;
    pressed_ = Hit{};
    if (GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    dismissing_ = true;
    CursorManager::SetWindowClickThrough(hwnd_, true);
    // The last frame (e.g. a just-picked tool) stays on screen while it
    // fades; no extra present for clearing the hover.
    hovered_ = Hit{};

    float scale = 1.0f;
    float opacity = 1.0f;
    CurrentMotionValues(scale, opacity);
    if (!StartMotion(scale, kExitToScale, opacity, 0.0f, kExitSeconds, false)) {
        HideImmediate();
        return;
    }
    const UINT delayMs = static_cast<UINT>(std::ceil(kExitSeconds * 1000.0)) + kExitTimerSlackMs;
    if (SetTimer(hwnd_, kExitTimerId, delayMs, nullptr) == 0) {
        HideImmediate();
        return;
    }
    // Hand the cursor back to the canvas on frame 0 of the fade-out.
    if (const auto cb = callbacks_.onCursorRefresh) {
        cb();
    }
}

void RadialMenu::HideImmediate() {
    const bool wasVisible = visible_;
    holdTracking_ = false;
    holdTrigger_ = RadialTrigger::TapOnly();
    penInRange_ = false;
    penTrackingActive_ = false;
    activePenId_ = 0;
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
    hovered_ = Hit{};
    pressed_ = Hit{};
    wheelAccum_ = 0;
    motion_ = Motion{};
    if (wasVisible) {
        if (const auto cb = callbacks_.onCursorRefresh) {
            cb();
        }
    }
}

void RadialMenu::FinishDismiss() {
    if (dismissing_) {
        HideImmediate();
    }
}

void RadialMenu::UpdateState(const ToolState& state) {
    const bool changed = !SameVisualState(state, state_);
    state_ = state;
    if (changed && visible_ && surface_) {
        Render();
    }
}

void RadialMenu::UpdateConfig(const AppConfig& config) {
    AppConfig next = config;
    for (D2D1_COLOR_F& c : next.palette) {
        c.a = 1.0f;
    }
    const bool changed = !SameVisualConfig(next, config_);
    config_ = next; // non-visual fields are kept silently
    captureAffinity_.Apply(hwnd_, config_.showUiInCapture, L"RadialMenu");
    if (changed && visible_ && surface_) {
        Render();
    }
}

bool RadialMenu::IsVisible() const {
    return visible_;
}

bool RadialMenu::IsDismissing() const {
    return dismissing_;
}

HWND RadialMenu::GetHwnd() const {
    return hwnd_;
}

uint64_t RadialMenu::GetPresentCount() const {
    return presentCount_;
}

bool RadialMenu::ContainsScreenPoint(POINT screenPt) const {
    if (!visible_ || dismissing_ || !hwnd_) {
        return false;
    }
    const POINT client{ screenPt.x - windowX_, screenPt.y - windowY_ };
    return IsOnDisc(client);
}

// ============================================================================
// Layout & resources
// ============================================================================

void RadialMenu::ComputeLayout(const MonitorInfo& monitor) {
    const float s = std::max(0.5f, monitor.ScaleX());
    scale_ = s;
    outerRadius_ = std::round(kOuterRadiusDip * s);
    const float padSide = std::round(kShadowPadSideDip * s);
    const float padTop = std::round(kShadowPadTopDip * s);
    const float padBottom = std::round(kShadowPadBottomDip * s);
    // Whole pixels everywhere, so the disc centre lands on a pixel corner.
    centerX_ = padSide + outerRadius_;
    centerY_ = padTop + outerRadius_;
    swapWidth_ = static_cast<UINT>(2.0f * (padSide + outerRadius_));
    swapHeight_ = static_cast<UINT>(padTop + 2.0f * outerRadius_ + padBottom);
}

// Centres the disc on the anchor, clamped so the whole ring (plus a small
// margin) stays on the monitor; the transparent shadow apron may overhang.
void RadialMenu::PlaceAt(POINT anchorScreenPt) {
    const int radius = static_cast<int>(outerRadius_);
    const int margin = static_cast<int>(std::round(kScreenMarginDip * scale_));
    const auto clampAxis = [&](LONG value, LONG lo, LONG hi) {
        const LONG minCenter = lo + margin + radius;
        const LONG maxCenter = hi - margin - radius;
        if (minCenter > maxCenter) {
            return (lo + hi) / 2;
        }
        return std::clamp(value, minCenter, maxCenter);
    };
    const LONG cx = clampAxis(anchorScreenPt.x, monitor_.bounds.left, monitor_.bounds.right);
    const LONG cy = clampAxis(anchorScreenPt.y, monitor_.bounds.top, monitor_.bounds.bottom);
    windowX_ = static_cast<int>(cx) - static_cast<int>(centerX_);
    windowY_ = static_cast<int>(cy) - static_cast<int>(centerY_);
}

bool RadialMenu::AllocateResources() {
    ID2D1DeviceContext* context = graphics_->GetD2DContext();
    IDCompositionDevice* dcomp = graphics_->GetDCompDevice();
    if (!context || !dcomp) {
        return false;
    }

    // 1. DirectComposition surface + offscreen D2D bitmap (avoids UI MPO/VRR side effects).
    HRESULT hr = dcomp->CreateSurface(swapWidth_, swapHeight_, DXGI_FORMAT_B8G8R8A8_UNORM,
                                      DXGI_ALPHA_MODE_PREMULTIPLIED, &surface_);
    if (FAILED(hr)) {
        DebugLogHr(L"RadialMenu: CreateSurface", hr);
        return false;
    }

    // 2. Offscreen D2D render target (must remain drawable so PresentBitmapToDCompSurface can blit it).
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    hr = context->CreateBitmap(D2D1::SizeU(swapWidth_, swapHeight_), nullptr, 0, &props, &backBitmap_);
    if (FAILED(hr)) {
        DebugLogHr(L"RadialMenu: CreateBitmap", hr);
        return false;
    }

    // 3. Brushes. Call through the base interface: ID2D1DeviceContext declares
    //    its own CreateGradientStopCollection overload set.
    ID2D1RenderTarget* renderTarget = context;
    hr = renderTarget->CreateSolidColorBrush(kGlassBottom, &brush_);
    if (FAILED(hr)) {
        DebugLogHr(L"RadialMenu: CreateSolidColorBrush", hr);
        return false;
    }
    const auto makeGradient = [&](const D2D1_GRADIENT_STOP* stops, UINT32 count, D2D1_POINT_2F start,
                                  D2D1_POINT_2F end, ComPtr<ID2D1GradientStopCollection>& outStops,
                                  ComPtr<ID2D1LinearGradientBrush>& outBrush) {
        HRESULT ghr = renderTarget->CreateGradientStopCollection(stops, count, D2D1_GAMMA_2_2,
                                                                 D2D1_EXTEND_MODE_CLAMP, &outStops);
        if (FAILED(ghr)) {
            DebugLogHr(L"RadialMenu: CreateGradientStopCollection", ghr);
            return false;
        }
        ghr = renderTarget->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(start, end),
                                                      outStops.Get(), &outBrush);
        if (FAILED(ghr)) {
            DebugLogHr(L"RadialMenu: CreateLinearGradientBrush", ghr);
            return false;
        }
        return true;
    };
    const D2D1_POINT_2F discTop = Pt(0.0f, centerY_ - outerRadius_);
    const D2D1_POINT_2F discBottom = Pt(0.0f, centerY_ + outerRadius_);

    const D2D1_GRADIENT_STOP glass[] = {
        { 0.00f, kGlassTop },
        { 1.00f, kGlassBottom },
    };
    const D2D1_GRADIENT_STOP glassOpaque[] = {
        { 0.00f, WithAlpha(kGlassTop, kGlassOpaqueTopAlpha) },
        { 1.00f, WithAlpha(kGlassBottom, kGlassOpaqueBottomAlpha) },
    };
    // Barely-there top light that is gone within the first quarter.
    const D2D1_GRADIENT_STOP sheen[] = {
        { 0.00f, { 1.0f, 1.0f, 1.0f, 0.022f } },
        { 0.24f, { 1.0f, 1.0f, 1.0f, 0.0f } },
        { 1.00f, { 1.0f, 1.0f, 1.0f, 0.0f } },
    };
    // Whisper-thin glass edge: faint top catchlight, near-invisible flanks,
    // soft bottom refraction.
    const D2D1_GRADIENT_STOP rim[] = {
        { 0.00f, { 1.0f, 1.0f, 1.0f, 0.10f } },
        { 0.25f, { 1.0f, 1.0f, 1.0f, 0.045f } },
        { 0.55f, { 1.0f, 1.0f, 1.0f, 0.030f } },
        { 1.00f, { 1.0f, 1.0f, 1.0f, 0.055f } },
    };
    // Active plate / chip inner rim; its end points are re-aimed per shape.
    const D2D1_GRADIENT_STOP chipRim[] = {
        { 0.00f, { 1.0f, 1.0f, 1.0f, 0.11f } },
        { 1.00f, { 1.0f, 1.0f, 1.0f, 0.02f } },
    };
    if (!makeGradient(glass, 2, discTop, discBottom, glassStops_, glassBrush_) ||
        !makeGradient(glassOpaque, 2, discTop, discBottom, glassOpaqueStops_, glassOpaqueBrush_) ||
        !makeGradient(sheen, 3, discTop, discBottom, sheenStops_, sheenBrush_) ||
        !makeGradient(rim, 4, discTop, discBottom, rimStops_, rimBrush_) ||
        !makeGradient(chipRim, 2, Pt(0.0f, 0.0f), Pt(0.0f, 1.0f), chipRimStops_, chipRimBrush_)) {
        return false;
    }

    // Frost grain: optional, the glass is complete without it.
    CreateGrainBrush(context);

    // Disc geometry (glass clip, shadow silhouette) + wedge selection plates.
    if (iconFactory_) {
        hr = iconFactory_->CreateEllipseGeometry(
            D2D1::Ellipse(Pt(centerX_, centerY_), outerRadius_, outerRadius_), &discGeometry_);
        if (FAILED(hr)) {
            DebugLogHr(L"RadialMenu: CreateEllipseGeometry", hr);
            discGeometry_.Reset();
        }
        BuildWedgeGeometries();
    }

    // Hub text: optional, the hub simply stays blank without it.
    CreateTextResources();

    // Elevation shadow: optional, the keyline keeps the disc crisp without it.
    BakeShadow();

    // 4. Composition tree: target -> root -> content(swap chain, scale, opacity).
    hr = dcomp->CreateTargetForHwnd(hwnd_, TRUE, &dcompTarget_);
    if (FAILED(hr)) {
        DebugLogHr(L"RadialMenu: CreateTargetForHwnd", hr);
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
        DebugLogHr(L"RadialMenu: create composition objects", hr);
        return false;
    }

    hr = contentVisual_->SetContent(surface_.Get());
    if (SUCCEEDED(hr)) {
        // The scale pivots on the disc centre, so the menu grows out of the cursor.
        hr = scaleTransform_->SetCenterX(centerX_);
    }
    if (SUCCEEDED(hr)) {
        hr = scaleTransform_->SetCenterY(centerY_);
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
        DebugLogHr(L"RadialMenu: build composition tree", hr);
        return false;
    }
    return true;
}

// Rounded selection plates for the eight tool wedges plus their 0.5 px inset
// rims, built once per Show() in swap-chain pixels.
bool RadialMenu::BuildWedgeGeometries() {
    const float s = scale_;
    const D2D1_POINT_2F c = Pt(centerX_, centerY_);
    const float halfSpan = kWedgeDeg * 0.5f;
    bool ok = true;
    for (size_t i = 0; i < kToolCount; ++i) {
        const float angle = WedgeAngle(i);
        wedgeGeometry_[i] = BuildRoundedSector(iconFactory_.Get(), strokeStyle_.Get(), c, angle, halfSpan,
                                               kPlateInnerDip * s, kPlateOuterDip * s, kPlateSideInsetDip * s,
                                               kPlateCornerDip * s);
        wedgeRimGeometry_[i] = BuildRoundedSector(iconFactory_.Get(), strokeStyle_.Get(), c, angle, halfSpan,
                                                  kPlateInnerDip * s + 0.5f, kPlateOuterDip * s - 0.5f,
                                                  kPlateSideInsetDip * s + 0.5f, kPlateCornerDip * s - 0.5f);
        ok = ok && wedgeGeometry_[i];
    }
    return ok;
}

void RadialMenu::ReleaseResources() {
    if (graphics_ && graphics_->GetD2DContext()) {
        graphics_->GetD2DContext()->SetTarget(nullptr);
    }

    IDCompositionDevice* dcomp = graphics_ ? graphics_->GetDCompDevice() : nullptr;
    const bool hadComposition = dcompTarget_ || rootVisual_ || contentVisual_;
    if (contentVisual_) {
        contentVisual_->SetEffect(nullptr);
        contentVisual_->SetTransform(static_cast<IDCompositionTransform*>(nullptr));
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
        // Flush the target's destruction so the HWND can be re-targeted on
        // the next Show().
        dcomp->Commit();
    }

    backdropBitmap_.Reset();
    shadowBitmap_.Reset();
    for (auto& g : wedgeGeometry_) {
        g.Reset();
    }
    for (auto& g : wedgeRimGeometry_) {
        g.Reset();
    }
    discGeometry_.Reset();
    primaryFormat_.Reset();
    secondaryFormat_.Reset();
    grainBrush_.Reset();
    grainBitmap_.Reset();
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
}

// Hub faces: Segoe UI Variable Text (classic Segoe UI fallback), Semibold
// 11 DIP name over a Medium 10 DIP tabular width, sized in physical pixels for
// the current monitor. CPU-only; recreated per Show().
bool RadialMenu::CreateTextResources() {
    primaryFormat_.Reset();
    secondaryFormat_.Reset();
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

    const auto make = [&](DWRITE_FONT_WEIGHT weight, float sizeDip, ComPtr<IDWriteTextFormat>& out) {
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
            DebugLogHr(L"RadialMenu: CreateTextFormat", hr);
            out.Reset();
            return false;
        }
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        // Pin the variable face's weight axis so Medium renders as 500.
        if (useAxes) {
            ComPtr<IDWriteTextFormat3> format3;
            if (SUCCEEDED(out.As(&format3))) {
                const DWRITE_FONT_AXIS_VALUE axis{ DWRITE_FONT_AXIS_TAG_WEIGHT, static_cast<float>(weight) };
                format3->SetFontAxisValues(&axis, 1);
            }
        }
        return true;
    };
    const bool primary = make(DWRITE_FONT_WEIGHT_SEMI_BOLD, kPrimaryFontDip, primaryFormat_);
    const bool secondary = make(DWRITE_FONT_WEIGHT_MEDIUM, kSecondaryFontDip, secondaryFormat_);
    return primary && secondary;
}

// Deterministic 64x64 frost-grain tile (same recipe as the toolbox).
bool RadialMenu::CreateGrainBrush(ID2D1DeviceContext* context) {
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
        DebugLogHr(L"RadialMenu: CreateBitmap (frost grain)", hr);
        grainBitmap_.Reset();
        return false;
    }
    hr = context->CreateBitmapBrush(
        grainBitmap_.Get(),
        D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP,
                                     D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR),
        &grainBrush_);
    if (FAILED(hr)) {
        DebugLogHr(L"RadialMenu: CreateBitmapBrush (frost grain)", hr);
        grainBrush_.Reset();
        grainBitmap_.Reset();
        return false;
    }
    return true;
}

// Bakes the airy elevation (ambient + key + contact) of the disc into a
// swap-chain-sized bitmap once per Show(), with the disc footprint punched
// out so the translucent glass never darkens over its own shadow.
bool RadialMenu::BakeShadow() {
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

    const D2D1_ELLIPSE disc = D2D1::Ellipse(Pt(centerX_, centerY_), outerRadius_, outerRadius_);
    context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    context->SetTransform(D2D1::Matrix3x2F::Identity());

    // 1. Opaque disc silhouette.
    context->SetTarget(silhouette.Get());
    context->BeginDraw();
    context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
    context->FillEllipse(disc, brush_.Get());
    HRESULT hr = context->EndDraw();
    context->SetTarget(nullptr);
    if (FAILED(hr)) {
        DebugLogHr(L"RadialMenu: EndDraw (shadow silhouette)", hr);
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
            hr = shadows[i]->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, kLayers[i].sigmaDip * scale_);
        }
        if (SUCCEEDED(hr)) {
            hr = shadows[i]->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::Vector4F(0.0f, 0.0f, 0.0f, kLayers[i].alpha));
        }
        if (SUCCEEDED(hr)) {
            hr = shadows[i]->SetValue(D2D1_SHADOW_PROP_OPTIMIZATION, D2D1_SHADOW_OPTIMIZATION_QUALITY);
        }
        if (FAILED(hr)) {
            DebugLogHr(L"RadialMenu: create shadow effect", hr);
            return false;
        }
    }

    context->SetTarget(baked.Get());
    context->BeginDraw();
    context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    for (size_t i = 0; i < shadows.size(); ++i) {
        const D2D1_POINT_2F offset = Pt(0.0f, kLayers[i].dropDip * scale_);
        context->DrawImage(shadows[i].Get(), &offset);
    }
    // 3. Punch out the disc footprint.
    context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    context->FillEllipse(disc, brush_.Get());
    context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    hr = context->EndDraw();
    context->SetTarget(nullptr);
    if (FAILED(hr)) {
        DebugLogHr(L"RadialMenu: EndDraw (shadow bake)", hr);
        return false;
    }

    shadowBitmap_ = std::move(baked);
    return true;
}

// Bakes the frosted vibrancy sample: the frozen desktop directly behind the
// resting disc, cropped with a 3-sigma apron (edge-clamped at the monitor
// border), Gaussian blurred, saturated and stored in a disc-sized bitmap.
// Runs once per Show(); Render() only blits it inside the circular clip.
bool RadialMenu::BakeBackdrop(ID2D1Bitmap1* source) {
    backdropBitmap_.Reset();
    ID2D1DeviceContext* context = graphics_ ? graphics_->GetD2DContext() : nullptr;
    if (!context || !source || outerRadius_ < 1.0f) {
        return false;
    }
    const D2D1_SIZE_U srcSize = source->GetPixelSize();
    if (srcSize.width == 0 || srcSize.height == 0) {
        return false;
    }

    // Disc bounding box in monitor-relative physical pixels.
    const float originX = static_cast<float>(windowX_ - monitor_.bounds.left) + centerX_ - outerRadius_;
    const float originY = static_cast<float>(windowY_ - monitor_.bounds.top) + centerY_ - outerRadius_;
    const auto side = static_cast<UINT>(2.0f * outerRadius_);
    const float sigma = kBackdropBlurSigmaDip * scale_;
    const float pad = std::ceil(3.0f * sigma);

    const D2D1_RECT_F cropRect = D2D1::RectF(
        std::max(0.0f, originX - pad),
        std::max(0.0f, originY - pad),
        std::min(static_cast<float>(srcSize.width), originX + static_cast<float>(side) + pad),
        std::min(static_cast<float>(srcSize.height), originY + static_cast<float>(side) + pad));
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
        DebugLogHr(L"RadialMenu: build backdrop effect graph", hr);
        return false;
    }

    ComPtr<ID2D1Bitmap1> baked;
    if (!CreateTargetBitmap(context, side, side, baked)) {
        return false;
    }

    context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    context->SetTransform(D2D1::Matrix3x2F::Identity());
    context->SetTarget(baked.Get());
    context->BeginDraw();
    context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    const D2D1_POINT_2F origin = Pt(0.0f, 0.0f);
    const D2D1_RECT_F sample = D2D1::RectF(originX, originY, originX + static_cast<float>(side),
                                           originY + static_cast<float>(side));
    context->DrawImage(saturation.Get(), &origin, &sample, D2D1_INTERPOLATION_MODE_LINEAR,
                       D2D1_COMPOSITE_MODE_SOURCE_COPY);
    hr = context->EndDraw();
    context->SetTarget(nullptr);
    if (FAILED(hr)) {
        // E.g. a bitmap from another (lost) device: fall back to the dense tint.
        DebugLogHr(L"RadialMenu: EndDraw (backdrop bake)", hr);
        return false;
    }

    backdropBitmap_ = std::move(baked);
    return true;
}

// ============================================================================
// DirectComposition animation
// ============================================================================

void RadialMenu::CurrentMotionValues(float& scale, float& opacity) const {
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

bool RadialMenu::StartMotion(float fromScale, float toScale, float fromOpacity, float toOpacity, double duration,
                             bool easeOut) {
    IDCompositionDevice* dcomp = graphics_ ? graphics_->GetDCompDevice() : nullptr;
    if (!dcomp || !scaleTransform_ || !effectGroup_ || duration <= 0.0) {
        return false;
    }

    // One cubic segment per property: ease-out 1 - (1 - u)^3 for the
    // entrance, ease-in u^3 for the exit (u = t / duration).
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
            c1 = static_cast<float>(3.0 * delta / d);
            c2 = static_cast<float>(-3.0 * delta / (d * d));
        }
        hr = anim->AddCubic(0.0, start, c1, c2, c3);
        if (SUCCEEDED(hr)) {
            hr = anim->End(d, end);
        }
        if (SUCCEEDED(hr)) {
            hr = setter(anim.Get());
        }
        return hr;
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
        DebugLogHr(L"RadialMenu: start composition animation", hr);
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

D2D1_POINT_2F RadialMenu::PolarPoint(float angleDeg, float radiusDip) const {
    const float a = angleDeg * kDegToRad;
    const float r = radiusDip * scale_;
    return Pt(centerX_ + r * std::cos(a), centerY_ + r * std::sin(a));
}

void RadialMenu::DrawIcon(ID2D1DeviceContext* context, size_t icon, D2D1_POINT_2F center,
                          const D2D1_COLOR_F& color, const D2D1_COLOR_F* accentColor) {
    const IconGeometry& geo = icons_[icon];
    const float k = scale_ * kIconDip / kIconGrid;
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
        brush_->SetColor(*accentColor);
        if (geo.accentFilled) {
            context->FillGeometry(geo.accent.Get(), brush_.Get());
        }
        if (geo.accentWidth > 0.0f) {
            context->DrawGeometry(geo.accent.Get(), brush_.Get(), geo.accentWidth, strokeStyle_.Get());
        }
    }
    context->SetTransform(D2D1::Matrix3x2F::Identity());
}

// Frosted selection surface: 1 px downward contact shadow, translucent white
// body and (when `rim` is given) a top-lit inner specular rim.
void RadialMenu::DrawRimmed(ID2D1DeviceContext* context, ID2D1Geometry* geometry, ID2D1Geometry* rim,
                            float fillAlpha) {
    if (!geometry) {
        return;
    }
    if (rim) {
        const float drop = std::max(1.0f, std::round(scale_));
        context->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, drop));
        brush_->SetColor(kChipShadow);
        context->FillGeometry(geometry, brush_.Get());
        context->SetTransform(D2D1::Matrix3x2F::Identity());
    }
    brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, fillAlpha));
    context->FillGeometry(geometry, brush_.Get());
    if (rim && chipRimBrush_) {
        D2D1_RECT_F bounds{};
        if (SUCCEEDED(rim->GetBounds(nullptr, &bounds))) {
            chipRimBrush_->SetStartPoint(Pt(0.0f, bounds.top));
            chipRimBrush_->SetEndPoint(Pt(0.0f, bounds.bottom));
            context->DrawGeometry(rim, chipRimBrush_.Get(), 1.0f);
        }
    }
}

// Two centred lines in the hub: the hovered item's name (or the active tool
// while resting) over the live brush width.
void RadialMenu::DrawHubText(ID2D1DeviceContext* context) {
    if (!dwriteFactory_ || !primaryFormat_ || !secondaryFormat_) {
        return;
    }

    wchar_t primary[32]{};
    const size_t activeTool = std::min<size_t>(static_cast<size_t>(state_.tool), kToolCount - 1);
    switch (hovered_.kind) {
    case HitKind::Tool:
        wcscpy_s(primary, kToolNames[std::min<size_t>(hovered_.id, kToolCount - 1)]);
        break;
    case HitKind::Size:
        wcscpy_s(primary, kSizeNames[std::min<size_t>(hovered_.id, kSizeCount - 1)]);
        break;
    case HitKind::Color: {
        const size_t i = std::min<size_t>(hovered_.id, kColorPaletteCount - 1);
        const D2D1_COLOR_F c = config_.palette[i];
        if (SameColor(c, kColorPalette[i])) {
            wcscpy_s(primary, kDefaultColorNames[i]);
        } else {
            const auto toByte = [](float v) {
                return static_cast<unsigned>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
            };
            swprintf_s(primary, L"#%02X%02X%02X", toByte(c.r), toByte(c.g), toByte(c.b));
        }
        break;
    }
    case HitKind::Hub:
        wcscpy_s(primary, holdTracking_ ? kToolNames[activeTool] : L"Close");
        break;
    case HitKind::None:
    default:
        wcscpy_s(primary, kToolNames[activeTool]);
        break;
    }
    // The Lasso has no brush: its readout is the live selection instead.
    const bool lassoReadout = hovered_.kind == HitKind::Tool
                                  ? hovered_.id == static_cast<size_t>(ToolType::Lasso)
                                  : state_.tool == ToolType::Lasso;
    wchar_t secondary[16]{};
    if (lassoReadout) {
        FormatSelectionText(state_.selectedCount, secondary, std::size(secondary));
    } else {
        FormatSizeText(ActiveSizeDip(), secondary, std::size(secondary));
    }

    const float s = scale_;
    const float boxW = 2.0f * kHubRadiusDip * s;
    const float boxH = kTextLineHeightDip * s;
    const float maxW = kTextMaxWidthDip * s;
    const auto drawLine = [&](const wchar_t* text, IDWriteTextFormat* format, float centerOffsetDip,
                              const D2D1_COLOR_F& color, bool tabular) {
        const auto length = static_cast<UINT32>(std::wcslen(text));
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(dwriteFactory_->CreateTextLayout(text, length, format, boxW, boxH, &layout))) {
            return;
        }
        const DWRITE_TEXT_RANGE all{ 0, length };
        if (tabular && tabularTypography_) {
            layout->SetTypography(tabularTypography_.Get(), all);
        }
        // Long names ("Highlighter") shrink just enough to stay inside the hub.
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics)) && metrics.width > maxW) {
            layout->SetFontSize(format->GetFontSize() * maxW / metrics.width, all);
        }
        const float left = std::round(centerX_ - boxW * 0.5f);
        const float top = std::round(centerY_ + centerOffsetDip * s - boxH * 0.5f);
        brush_->SetColor(color);
        context->DrawTextLayout(Pt(left, top), layout.Get(), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
    };
    drawLine(primary, primaryFormat_.Get(), kPrimaryCenterOffsetDip, kPrimaryText, false);
    drawLine(secondary, secondaryFormat_.Get(), kSecondaryCenterOffsetDip, kSecondaryText, true);
}

bool RadialMenu::Render(bool commit) {
    if (!surface_ || !backBitmap_ || !brush_) {
        return false;
    }
    captureAffinity_.Apply(hwnd_, config_.showUiInCapture, L"RadialMenu");

    ID2D1DeviceContext* context = graphics_->GetD2DContext();
    const float s = scale_;
    const D2D1_POINT_2F center = Pt(centerX_, centerY_);
    const D2D1_ELLIPSE disc = D2D1::Ellipse(center, outerRadius_, outerRadius_);
    const D2D1_RECT_F discBox = D2D1::RectF(centerX_ - outerRadius_, centerY_ - outerRadius_,
                                            centerX_ + outerRadius_, centerY_ + outerRadius_);

    context->SetTarget(backBitmap_.Get());
    context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    context->SetTransform(D2D1::Matrix3x2F::Identity());
    context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    // Premultiplied transparent target: grayscale text AA (ClearType would fringe).
    const D2D1_TEXT_ANTIALIAS_MODE previousTextAa = context->GetTextAntialiasMode();
    context->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    context->BeginDraw();
    context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    // --- Elevation shadow (baked once per Show()). ---------------------------
    if (shadowBitmap_) {
        const D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, static_cast<float>(swapWidth_),
                                             static_cast<float>(swapHeight_));
        context->DrawBitmap(shadowBitmap_.Get(), &full, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                            nullptr, nullptr);
    }

    // --- Frosted glass body: one circular clip, every glass layer inside. ----
    const bool frosted = static_cast<bool>(backdropBitmap_);
    ID2D1Brush* tint = frosted ? glassBrush_.Get() : glassOpaqueBrush_.Get();
    if (discGeometry_) {
        context->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), discGeometry_.Get(),
                                                  D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
                           nullptr);
        if (frosted) {
            const D2D1_SIZE_U size = backdropBitmap_->GetPixelSize();
            const D2D1_RECT_F dest = D2D1::RectF(discBox.left, discBox.top,
                                                 discBox.left + static_cast<float>(size.width),
                                                 discBox.top + static_cast<float>(size.height));
            context->DrawBitmap(backdropBitmap_.Get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                                nullptr, nullptr);
        }
        if (tint) {
            context->FillRectangle(discBox, tint);
        }
        if (grainBrush_) {
            context->FillRectangle(discBox, grainBrush_.Get());
        }
        if (sheenBrush_) {
            context->FillRectangle(discBox, sheenBrush_.Get());
        }
        context->PopLayer();
    } else {
        if (tint) {
            context->FillEllipse(disc, tint);
        }
        if (sheenBrush_) {
            context->FillEllipse(disc, sheenBrush_.Get());
        }
    }

    // --- Rim: dark outer hairline + whisper specular bevel. -------------------
    // The two 1 px strokes abut at -0.25 px, so the edge reads as one seam.
    brush_->SetColor(kKeyline);
    context->DrawEllipse(D2D1::Ellipse(center, outerRadius_ + 0.25f, outerRadius_ + 0.25f), brush_.Get(), 1.0f);
    if (rimBrush_) {
        context->DrawEllipse(D2D1::Ellipse(center, outerRadius_ - 0.75f, outerRadius_ - 0.75f), rimBrush_.Get(),
                             1.0f);
    }

    const D2D1_COLOR_F inkColor = config_.palette[static_cast<size_t>(
        std::clamp(state_.colorIndex, 0, static_cast<int>(kColorPaletteCount) - 1))];
    const auto isHovered = [this](HitKind kind, size_t id) {
        return hovered_.kind == kind && hovered_.id == id;
    };
    const auto isPressed = [this](HitKind kind, size_t id) {
        return pressed_.kind == kind && pressed_.id == id && pressed_ == hovered_;
    };
    const auto selectionAlpha = [](bool active, bool hovered, bool pressed) {
        if (pressed) {
            return active ? kActiveHoverFillAlpha + 0.03f : kPressedFillAlpha;
        }
        if (active) {
            return hovered ? kActiveHoverFillAlpha : kActiveFillAlpha;
        }
        return hovered ? kHoverFillAlpha : 0.0f;
    };

    // --- Outer ring: tool wedges. ---------------------------------------------
    for (size_t i = 0; i < kToolCount; ++i) {
        const bool active = static_cast<size_t>(state_.tool) == i;
        const bool hovered = isHovered(HitKind::Tool, i);
        const bool pressed = isPressed(HitKind::Tool, i);
        const float alpha = selectionAlpha(active, hovered, pressed);
        if (alpha > 0.0f) {
            DrawRimmed(context, wedgeGeometry_[i].Get(), active ? wedgeRimGeometry_[i].Get() : nullptr, alpha);
        }
    }
    brush_->SetColor(kWedgeDivider);
    for (size_t i = 0; i < kToolCount; ++i) {
        const float boundary = WedgeAngle(i) + kWedgeDeg * 0.5f;
        context->DrawLine(PolarPoint(boundary, kDividerInnerDip), PolarPoint(boundary, kDividerOuterDip),
                          brush_.Get(), 1.0f);
    }
    for (size_t i = 0; i < kToolCount; ++i) {
        const bool active = static_cast<size_t>(state_.tool) == i;
        const bool hovered = isHovered(HitKind::Tool, i);
        const D2D1_COLOR_F color = active ? kIconActive : (hovered ? kIconHover : kIconIdle);
        const bool inked = i == kIconPen || i == kIconHighlighter;
        DrawIcon(context, kIconPen + i, PolarPoint(WedgeAngle(i), kIconRadiusDip), color,
                 inked ? &inkColor : nullptr);
    }

    // --- Zone hairlines: ring boundary + gap ticks. ---------------------------
    brush_->SetColor(kRingHairline);
    const float ringR = kRingHairlineDip * s - 0.5f;
    context->DrawEllipse(D2D1::Ellipse(center, ringR, ringR), brush_.Get(), 1.0f);
    brush_->SetColor(kGapTick);
    for (const float tick : kGapTickDeg) {
        context->DrawLine(PolarPoint(tick, kGapTickInnerDip), PolarPoint(tick, kGapTickOuterDip), brush_.Get(),
                          std::max(1.0f, std::round(s)), strokeStyle_.Get());
    }

    // --- Inner ring, bottom arc: S / M / L size chips. -------------------------
    const std::array<float, 3>& sizes = SizesForTool(config_, state_.tool);
    const float chipR = kSizeChipDiameterDip * 0.5f * s;
    for (size_t i = 0; i < kSizeCount; ++i) {
        const D2D1_POINT_2F c = PolarPoint(SizeAngle(i), kInnerItemRadiusDip);
        const bool active = SizeSlot(state_.size) == i;
        const bool hovered = isHovered(HitKind::Size, i);
        const bool pressed = isPressed(HitKind::Size, i);
        const float alpha = selectionAlpha(active, hovered, pressed);
        if (alpha > 0.0f) {
            if (active) {
                const float drop = std::max(1.0f, std::round(s));
                brush_->SetColor(kChipShadow);
                context->FillEllipse(D2D1::Ellipse(Pt(c.x, c.y + drop), chipR, chipR), brush_.Get());
            }
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, alpha));
            context->FillEllipse(D2D1::Ellipse(c, chipR, chipR), brush_.Get());
            if (active && chipRimBrush_) {
                chipRimBrush_->SetStartPoint(Pt(0.0f, c.y - chipR));
                chipRimBrush_->SetEndPoint(Pt(0.0f, c.y + chipR));
                context->DrawEllipse(D2D1::Ellipse(c, chipR - 0.5f, chipR - 0.5f), chipRimBrush_.Get(), 1.0f);
            }
        }
        float diameter = SizeGlyphDip(state_.tool, sizes[i]) * s;
        if (pressed) {
            diameter *= 0.88f;
        }
        brush_->SetColor(active ? kIconActive : (hovered ? kIconHover : kIconIdle));
        if (state_.tool == ToolType::Eraser) {
            const float stroke = kEraserRingStrokeDip * s;
            const float ringRadius = std::max(1.0f, (diameter - stroke) * 0.5f);
            context->DrawEllipse(D2D1::Ellipse(c, ringRadius, ringRadius), brush_.Get(), stroke);
        } else {
            const float dotR = diameter * 0.5f;
            context->FillEllipse(D2D1::Ellipse(c, dotR, dotR), brush_.Get());
        }
    }

    // --- Inner ring, top arc: colour swatches. --------------------------------
    for (size_t i = 0; i < kColorPaletteCount; ++i) {
        const D2D1_POINT_2F c = PolarPoint(SwatchAngle(i), kInnerItemRadiusDip);
        const bool active = state_.colorIndex == static_cast<int>(i);
        const bool hovered = isHovered(HitKind::Color, i);
        const bool pressed = isPressed(HitKind::Color, i);
        float radius = kSwatchDiameterDip * 0.5f * s;
        if (pressed) {
            radius *= 0.90f;
        } else if (hovered) {
            radius += kSwatchHoverGrowDip * s;
        }
        // Classic macOS concentric selection: white ring, transparent gap.
        if (active) {
            const float ringRadius =
                kSwatchDiameterDip * 0.5f * s + (kSwatchRingGapDip + kSwatchRingDip * 0.5f) * s;
            brush_->SetColor(kSwatchRing);
            context->DrawEllipse(D2D1::Ellipse(c, ringRadius, ringRadius), brush_.Get(), kSwatchRingDip * s);
        }
        brush_->SetColor(kSwatchEdge);
        context->DrawEllipse(D2D1::Ellipse(c, radius + 0.5f, radius + 0.5f), brush_.Get(), 1.0f);
        brush_->SetColor(config_.palette[i]);
        context->FillEllipse(D2D1::Ellipse(c, radius, radius), brush_.Get());
        brush_->SetColor(WithAlpha(kSwatchRim, hovered ? 0.22f : kSwatchRim.a));
        context->DrawEllipse(D2D1::Ellipse(c, radius - 0.5f, radius - 0.5f), brush_.Get(), 1.0f);
    }

    // --- Hub: recessed dark-glass well + readout. -----------------------------
    const float hubR = kHubHairlineDip * s;
    brush_->SetColor(kHubWell);
    context->FillEllipse(D2D1::Ellipse(center, hubR, hubR), brush_.Get());
    const bool hubHovered = hovered_.kind == HitKind::Hub && !holdTracking_;
    if (hubHovered) {
        brush_->SetColor(pressed_.kind == HitKind::Hub ? kHubPressedWash : kHubHoverWash);
        context->FillEllipse(D2D1::Ellipse(center, hubR, hubR), brush_.Get());
    }
    brush_->SetColor(kHubHairline);
    context->DrawEllipse(D2D1::Ellipse(center, hubR - 0.5f, hubR - 0.5f), brush_.Get(), 1.0f);
    DrawHubText(context);

    HRESULT hr = context->EndDraw();
    context->SetTextAntialiasMode(previousTextAa);
    // The D2D context is shared with FreezeCanvas: never leave it targeting us.
    context->SetTarget(nullptr);
    if (FAILED(hr)) {
        DebugLogHr(IsDeviceLostHr(hr) ? L"RadialMenu: EndDraw (device lost)" : L"RadialMenu: EndDraw", hr);
        return false;
    }

    if (!graphics_->PresentBitmapToDCompSurface(surface_.Get(), backBitmap_.Get(), swapWidth_, swapHeight_,
                                                commit, L"RadialMenu")) {
        return false;
    }
    ++presentCount_;
    return true;
}

// ============================================================================
// Hit testing & input
// ============================================================================

float RadialMenu::ActiveSizeDip() const {
    return SizesForTool(config_, state_.tool)[SizeSlot(state_.size)];
}

bool RadialMenu::IsOnDisc(POINT clientPt) const {
    const float dx = static_cast<float>(clientPt.x) + 0.5f - centerX_;
    const float dy = static_cast<float>(clientPt.y) + 0.5f - centerY_;
    return outerRadius_ > 0.0f && dx * dx + dy * dy <= outerRadius_ * outerRadius_;
}

// Polar hit test around the disc centre. With `flick` (right button held)
// the outer wedges extend to infinity, so a quick flick past the rim still
// lands on the tool in that direction.
RadialMenu::Hit RadialMenu::HitTest(POINT clientPt, bool flick) const {
    if (scale_ <= 0.0f || outerRadius_ <= 0.0f) {
        return Hit{};
    }
    const float dx = static_cast<float>(clientPt.x) + 0.5f - centerX_;
    const float dy = static_cast<float>(clientPt.y) + 0.5f - centerY_;
    const float r = std::sqrt(dx * dx + dy * dy) / scale_;
    if (r <= kHubRadiusDip) {
        return Hit{ HitKind::Hub, 0 };
    }
    const float angle = std::atan2(dy, dx) / kDegToRad;

    if (r <= kInnerRingOuterDip) {
        // Nearest inner-ring item by angle: the whole band is a target, the
        // 36 deg gaps split between their neighbours.
        Hit best{};
        float bestDelta = 1000.0f;
        for (size_t i = 0; i < kColorPaletteCount; ++i) {
            const float delta = std::fabs(AngleDelta(angle, SwatchAngle(i)));
            if (delta < bestDelta) {
                bestDelta = delta;
                best = Hit{ HitKind::Color, static_cast<uint8_t>(i) };
            }
        }
        for (size_t i = 0; i < kSizeCount; ++i) {
            const float delta = std::fabs(AngleDelta(angle, SizeAngle(i)));
            if (delta < bestDelta) {
                bestDelta = delta;
                best = Hit{ HitKind::Size, static_cast<uint8_t>(i) };
            }
        }
        return best;
    }

    if (r <= kOuterRadiusDip || flick) {
        const float steps = std::round(AngleDelta(angle, kFirstWedgeDeg) / kWedgeDeg);
        int index = static_cast<int>(steps) % static_cast<int>(kToolCount);
        if (index < 0) {
            index += static_cast<int>(kToolCount);
        }
        return Hit{ HitKind::Tool, static_cast<uint8_t>(index) };
    }
    return Hit{};
}

void RadialMenu::SetInteraction(Hit hovered, Hit pressed) {
    if (hovered == hovered_ && pressed == pressed_) {
        return;
    }
    hovered_ = hovered;
    pressed_ = pressed;
    if (visible_ && surface_) {
        Render();
    }
}

// Picks an item. The pick is shown at once (one present), so the confirmed
// selection is what fades out when the menu dismisses; the callback, copied
// first because it may call Shutdown(), fires last.
void RadialMenu::Activate(Hit hit, bool fromFlick) {
    switch (hit.kind) {
    case HitKind::Tool: {
        const auto cb = callbacks_.onSelectTool;
        const auto tool = static_cast<ToolType>(std::min<size_t>(hit.id, kToolCount - 1));
        hovered_ = hit;
        pressed_ = Hit{};
        state_.tool = tool;
        Render();
        Dismiss();
        if (cb) {
            cb(tool);
        }
        break;
    }
    case HitKind::Color:
    case HitKind::Size: {
        const bool isColor = hit.kind == HitKind::Color;
        const auto colorCb = callbacks_.onSelectColor;
        const auto sizeCb = callbacks_.onSelectSize;
        if (isColor) {
            state_.colorIndex = static_cast<int>(std::min<size_t>(hit.id, kColorPaletteCount - 1));
        } else {
            state_.size = static_cast<BrushSize>(std::min<size_t>(hit.id, kSizeCount - 1));
        }
        hovered_ = hit;
        pressed_ = Hit{};
        Render();
        if (fromFlick) {
            Dismiss();
        }
        if (isColor && colorCb) {
            colorCb(static_cast<int>(hit.id));
        } else if (!isColor && sizeCb) {
            sizeCb(static_cast<BrushSize>(hit.id));
        }
        break;
    }
    case HitKind::Hub:
        if (!fromFlick) {
            Dismiss();
        }
        break;
    case HitKind::None:
    default:
        break;
    }
}

// Right button released after a hold: pick whatever the flick points at, or
// (released on the hub) stay open as a tap-to-click menu.
void RadialMenu::FinishHoldRelease(POINT clientPt) {
    holdTracking_ = false;
    holdTrigger_ = RadialTrigger::TapOnly();
    penTrackingActive_ = false;
    activePenId_ = 0;
    if (GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    const Hit hit = HitTest(clientPt, true);
    if (hit.kind == HitKind::Tool || hit.kind == HitKind::Color || hit.kind == HitKind::Size) {
        Activate(hit, true);
        return;
    }
    // Hub: tap mode from here on; the hub now reads "Close".
    TrackLeave();
    hovered_ = Hit{ HitKind::None, 0 }; // force the re-render below
    SetInteraction(hit, Hit{});
    if (const auto cb = callbacks_.onCursorRefresh) {
        cb();
    } else if (hwnd_) {
        SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_),
                     MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    }
}

void RadialMenu::TrackLeave() {
    if (trackingMouse_ || holdTracking_ || !hwnd_) {
        return;
    }
    TRACKMOUSEEVENT tme{};
    tme.cbSize = sizeof(tme);
    tme.dwFlags = TME_LEAVE;
    tme.hwndTrack = hwnd_;
    if (TrackMouseEvent(&tme)) {
        trackingMouse_ = true;
    }
}

// Applies a wheel edit: show it at once, then let the app apply and persist it.
void RadialMenu::CommitConfig(const AppConfig& next) {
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

// Tunes the active tool's active preset; steps and limits mirror the
// FloatingToolbox (and AppConfig::Sanitize()).
bool RadialMenu::ApplyWheelSteps(int steps, bool fast) {
    if (steps == 0 || state_.tool == ToolType::Lasso) {
        return false; // the Lasso has no brush size to tune
    }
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
    AppConfig next = config_;
    float& value = SizesForTool(next, state_.tool)[SizeSlot(state_.size)];
    const float raw = value + static_cast<float>(steps) * step * (fast ? kWheelFastMultiplier : 1.0f);
    value = std::clamp(std::round(raw * 2.0f) * 0.5f, lo, hi);
    const bool changed = !SameVisualConfig(next, config_);
    CommitConfig(next);
    return changed;
}

LRESULT CALLBACK RadialMenu::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    RadialMenu* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* createStruct = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<RadialMenu*>(createStruct->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->hwnd_ = hwnd;
        }
    } else {
        self = reinterpret_cast<RadialMenu*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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

bool RadialMenu::HandlePointerMessage(UINT msg, WPARAM wParam) {
    const UINT32 pointerId = GET_POINTERID_WPARAM(wParam);
    POINTER_INPUT_TYPE pointerType = PT_POINTER;
    if (!GetPointerType(pointerId, &pointerType)) {
        return false;
    }
    if (pointerType == PT_TOUCH) {
        return penInRange_ || activePenId_ != 0 || IsPenHoldActive();
    }
    if (pointerType != PT_PEN) {
        return false;
    }
    if (!visible_ || dismissing_) {
        // Keep shared barrel state accurate even if a queued pointer message
        // lands here during the 110 ms fade-out.
        if (msg == WM_POINTERLEAVE && IS_POINTER_INRANGE_WPARAM(wParam) == 0) {
            BarrelDown() = false;
        } else if (msg == WM_POINTERUPDATE || msg == WM_POINTERDOWN || msg == WM_POINTERUP ||
                   msg == WM_POINTERENTER) {
            POINTER_PEN_INFO penInfo{};
            if (GetPointerPenInfo(pointerId, &penInfo)) {
                BarrelDown() = CursorManager::IsPenBarrelDown(penInfo);
            }
        }
        return true; // consume so pen input never promotes to mouse while fading
    }

    switch (msg) {
    case WM_POINTERENTER: {
        penInRange_ = true;
        POINTER_PEN_INFO penInfo{};
        if (GetPointerPenInfo(pointerId, &penInfo)) {
            const bool barrelNow = CursorManager::IsPenBarrelDown(penInfo);
            const bool secondBtnDown =
                penInfo.pointerInfo.ButtonChangeType == POINTER_CHANGE_SECONDBUTTON_DOWN;
            lastPenScreenPt_ = penInfo.pointerInfo.ptPixelLocation;
            if (IsHoldTracking()) {
                NotifyPenPointerUpdate(penInfo.pointerInfo.ptPixelLocation, barrelNow);
                return true;
            }
            const bool barrelEdge = !BarrelDown() && (barrelNow || secondBtnDown);
            BarrelDown() = barrelNow;
            if (barrelEdge) {
                Dismiss();
                return true;
            }
            POINT clientPt = penInfo.pointerInfo.ptPixelLocation;
            ScreenToClient(hwnd_, &clientPt);
            const Hit hit = HitTest(clientPt, false);
            if (!(hit == hovered_)) {
                wheelAccum_ = 0;
                SetInteraction(hit, pressed_);
            }
        }
        return true;
    }

    case WM_POINTERUPDATE: {
        POINTER_PEN_INFO penInfo{};
        if (!GetPointerPenInfo(pointerId, &penInfo)) {
            return true;
        }
        penInRange_ = true;
        const bool barrelNow = CursorManager::IsPenBarrelDown(penInfo);
        lastPenScreenPt_ = penInfo.pointerInfo.ptPixelLocation;
        if (IsHoldTracking()) {
            NotifyPenPointerUpdate(penInfo.pointerInfo.ptPixelLocation, barrelNow);
            return true;
        }
        const bool secondBtnDown =
            penInfo.pointerInfo.ButtonChangeType == POINTER_CHANGE_SECONDBUTTON_DOWN;
        const bool barrelEdge = !BarrelDown() && (barrelNow || secondBtnDown);
        BarrelDown() = barrelNow;
        if (barrelEdge) {
            CursorManager::StylusTrace(L"Radial UPDATE(tap) barrelEdge -> Dismiss");
            Dismiss();
            return true;
        }
        POINT clientPt = penInfo.pointerInfo.ptPixelLocation;
        ScreenToClient(hwnd_, &clientPt);
        const Hit hit = HitTest(clientPt, false);
        if (!(hit == hovered_)) {
            wheelAccum_ = 0;
            SetInteraction(hit, pressed_);
        }
        return true;
    }

    case WM_POINTERDOWN: {
        POINTER_PEN_INFO penInfo{};
        if (!GetPointerPenInfo(pointerId, &penInfo)) {
            return true;
        }
        penInRange_ = true;
        const bool barrelNow = CursorManager::IsPenBarrelDown(penInfo);
        const bool secondBtnDown =
            penInfo.pointerInfo.ButtonChangeType == POINTER_CHANGE_SECONDBUTTON_DOWN;
        lastPenScreenPt_ = penInfo.pointerInfo.ptPixelLocation;
        if (IsHoldTracking()) {
            NotifyPenPointerUpdate(penInfo.pointerInfo.ptPixelLocation, barrelNow);
            return true;
        }
        const bool barrelEdge = !BarrelDown() && (barrelNow || secondBtnDown);
        BarrelDown() = barrelNow;
        if (barrelEdge) {
            Dismiss();
            return true;
        }
        if (barrelNow) {
            return true;
        }
        POINT clientPt = penInfo.pointerInfo.ptPixelLocation;
        ScreenToClient(hwnd_, &clientPt);
        const Hit hit = HitTest(clientPt, false);
        if (hit.kind != HitKind::None) {
            activePenId_ = pointerId;
            SetInteraction(hit, hit);
        }
        return true;
    }

    case WM_POINTERUP: {
        POINTER_PEN_INFO penInfo{};
        const bool gotInfo = GetPointerPenInfo(pointerId, &penInfo) != FALSE;
        const bool barrelNow = gotInfo ? CursorManager::IsPenBarrelDown(penInfo) : false;
        const POINT screenPt = gotInfo ? penInfo.pointerInfo.ptPixelLocation : lastPenScreenPt_;
        lastPenScreenPt_ = screenPt;
        if (IsHoldTracking()) {
            NotifyPenPointerUpdate(screenPt, barrelNow);
            return true;
        }
        BarrelDown() = barrelNow;
        if (activePenId_ == pointerId) {
            activePenId_ = 0;
            const Hit pressed = pressed_;
            pressed_ = Hit{};
            POINT clientPt = screenPt;
            ScreenToClient(hwnd_, &clientPt);
            const Hit hit = HitTest(clientPt, false);
            const bool activate = pressed.kind != HitKind::None && pressed == hit && !dismissing_ && visible_;
            if (activate) {
                Activate(hit, false);
            } else if ((pressed.kind != HitKind::None || !(hit == hovered_)) && visible_ && !dismissing_) {
                hovered_ = hit;
                Render();
            }
        }
        return true;
    }

    case WM_POINTERLEAVE: {
        const bool stillInRange = IS_POINTER_INRANGE_WPARAM(wParam) != 0;
        penInRange_ = false;
        if (!stillInRange) {
            BarrelDown() = false;
        }
        if (IsPenHoldActive()) {
            // Only finish if the stylus physically left digitizer range; moving
            // past the disc edge onto FreezeCanvas keeps the flick hold alive.
            if (!stillInRange) {
                NotifyPenPointerLeave();
            }
            return true;
        }
        if (!holdTracking_ && activePenId_ == 0 && pressed_.kind == HitKind::None) {
            wheelAccum_ = 0;
            SetInteraction(Hit{}, Hit{});
        }
        return true;
    }

    case WM_POINTERCAPTURECHANGED:
        if (activePenId_ == pointerId) {
            activePenId_ = 0;
            if (pressed_.kind != HitKind::None) {
                SetInteraction(hovered_, Hit{});
            }
        }
        return true;

    default:
        return false;
    }
}

LRESULT RadialMenu::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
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
        // The shadow apron and the corners outside the disc fall through.
        return IsOnDisc(pt) ? HTCLIENT : HTTRANSPARENT;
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
            Hit hit = hovered_;
            POINT pt{};
            if (GetCursorPos(&pt) && ScreenToClient(hwnd_, &pt)) {
                hit = HitTest(pt, holdTracking_);
            }
            const bool overItem = hit.kind != HitKind::None && !(hit.kind == HitKind::Hub && holdTracking_);
            SetCursor(overItem ? CursorManager::Hand() : CursorManager::Arrow());
            return TRUE;
        }
        break;

    case WM_MOUSEMOVE: {
        if (!visible_ || dismissing_) {
            return 0;
        }
        if (IsPenHoldActive() || activePenId_ != 0 || CursorManager::IsPenMouseMessage()) {
            return 0; // handled natively via WM_POINTER*
        }
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (holdTracking_) {
            // The release may have been swallowed (e.g. by a hook or a lost
            // capture race): treat a move with the trigger already up as the
            // release itself.
            if (!IsHoldTriggerStillDown()) {
                FinishHoldRelease(pt);
                return 0;
            }
        } else {
            TrackLeave();
        }
        const Hit hit = HitTest(pt, holdTracking_);
        if (!(hit == hovered_)) {
            wheelAccum_ = 0;
            SetInteraction(hit, pressed_);
            // Win32 suppresses WM_SETCURSOR while SetCapture() is held; route
            // through our own WM_SETCURSOR handler so it stays the sole owner.
            if (holdTracking_ && hwnd_) {
                SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_),
                             MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
            }
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        if (holdTracking_) {
            return 0; // captured: the hover follows the flick, not the window
        }
        wheelAccum_ = 0;
        if (pressed_.kind == HitKind::None) {
            SetInteraction(Hit{}, Hit{});
        }
        return 0;

    case WM_RBUTTONUP: {
        if (IsPenHoldActive() || CursorManager::IsPenMouseMessage()) {
            return 0;
        }
        if (holdTracking_ && !dismissing_ &&
            holdTrigger_.kind == RadialTrigger::Kind::MouseButton &&
            static_cast<MouseBindButton>(holdTrigger_.code) == MouseBindButton::Right) {
            FinishHoldRelease(POINT{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) });
        }
        return 0;
    }

    case WM_MBUTTONUP: {
        if (holdTracking_ && !dismissing_ &&
            holdTrigger_.kind == RadialTrigger::Kind::MouseButton &&
            static_cast<MouseBindButton>(holdTrigger_.code) == MouseBindButton::Middle) {
            FinishHoldRelease(POINT{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) });
        }
        return 0;
    }

    case WM_XBUTTONUP: {
        if (holdTracking_ && !dismissing_ &&
            holdTrigger_.kind == RadialTrigger::Kind::MouseButton) {
            const WORD xBtn = GET_XBUTTON_WPARAM(wParam);
            const MouseBindButton released =
                xBtn == XBUTTON1 ? MouseBindButton::XButton1
                : xBtn == XBUTTON2 ? MouseBindButton::XButton2
                                   : MouseBindButton::None;
            if (released != MouseBindButton::None &&
                released == static_cast<MouseBindButton>(holdTrigger_.code)) {
                FinishHoldRelease(POINT{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) });
                return TRUE;
            }
        }
        break;
    }

    case WM_RBUTTONDOWN:
        if (IsPenHoldActive() || activePenId_ != 0 || CursorManager::IsPenMouseMessage()) {
            return 0;
        }
        // Tap mode: a right click on the menu closes it.
        if (!holdTracking_ && visible_ && !dismissing_) {
            Dismiss();
        }
        return 0;

    case WM_LBUTTONDOWN: {
        if (holdTracking_ || dismissing_ || !visible_ || activePenId_ != 0 ||
            CursorManager::IsPenMouseMessage()) {
            return 0;
        }
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        const Hit hit = HitTest(pt, false);
        if (hit.kind != HitKind::None) {
            SetCapture(hwnd_);
            SetInteraction(hit, hit);
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        if (holdTracking_ || activePenId_ != 0 || CursorManager::IsPenMouseMessage()) {
            return 0;
        }
        const Hit pressed = pressed_;
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        const Hit hit = HitTest(pt, false);

        // Clear pressed before releasing capture so WM_CAPTURECHANGED is a no-op.
        pressed_ = Hit{};
        if (GetCapture() == hwnd_) {
            ReleaseCapture();
        }
        // Standard button semantics: fire only when released over the same
        // item that was pressed.
        const bool activate = pressed.kind != HitKind::None && pressed == hit && !dismissing_ && visible_;
        if (activate) {
            Activate(hit, false); // presents the released look with the pick
        } else if ((pressed.kind != HitKind::None || !(hit == hovered_)) && visible_ && !dismissing_) {
            hovered_ = hit;
            Render();
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        // Delivered here when Windows routes wheel input to the window under
        // the cursor (the default "scroll inactive windows" behaviour).
        if (!visible_ || dismissing_) {
            return 0;
        }
        wheelAccum_ += GET_WHEEL_DELTA_WPARAM(wParam);
        const int steps = wheelAccum_ / WHEEL_DELTA;
        wheelAccum_ -= steps * WHEEL_DELTA;
        const bool fast = (GET_KEYSTATE_WPARAM(wParam) & MK_SHIFT) != 0;
        ApplyWheelSteps(steps, fast);
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (holdTracking_) {
            // Capture taken elsewhere mid-hold: stay open in tap mode; a
            // hovered hub now reads "Close".
            holdTracking_ = false;
            if (hovered_.kind == HitKind::Hub && visible_ && !dismissing_ && surface_) {
                Render();
            }
        }
        if (pressed_.kind != HitKind::None) {
            SetInteraction(hovered_, Hit{});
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
