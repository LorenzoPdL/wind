#include "StrokeEngine.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <span>
#include <utility>

namespace wind {

namespace {

using PointSpan = std::span<const D2D1_POINT_2F>;
using PressureSpan = std::span<const float>;

// Windows Ink pen pressure response: maps normalized [0, 1] stylus pressure to
// a multiplier on the tool's base width, smoothed with a light EMA to suppress
// digitizer noise without feeling laggy.
constexpr float kPressureMinScale = 0.22f;
constexpr float kPressureMaxScale = 1.28f;
constexpr float kPressureGamma = 0.85f;
constexpr float kPressureEmaAlpha = 0.45f;

// Freehand capture. Consecutive pointer samples closer than the active spacing
// are dropped, so 1000-4000 Hz mice do not produce micro-kinks.
//   Smoothing off: tight 1 px raw capture, drawn as a crisp polyline.
//   Smoothing on:  spacing lerps 1.2 -> 4.5 DIP with strength, plus an EMA
//                  stabilizer (alpha = 1 - 0.68 * strength) above 0.05.
constexpr float kRawPointSpacing = 1.0f;
constexpr float kSmoothSpacingMinDip = 1.2f;
constexpr float kSmoothSpacingMaxDip = 4.5f;
constexpr float kSmoothingOffStrength = 0.001f;
constexpr float kEmaMinStrength = 0.05f;
constexpr float kEmaStrengthWeight = 0.68f;
// The exact release point is always recorded unless it duplicates the last one.
constexpr float kFinalPointEpsilon = 0.5f;
// Minimum shift (px) or pressure delta from the last dirtied provisional tip.
constexpr float kTentativeMinDelta = 0.20f;
constexpr float kTentativePressureEpsilon = 0.005f;

// Shape styles.
constexpr float kMinCornerRadius = 0.5f;                  // below this a Rectangle stays sharp
constexpr std::array<float, 2> kDashPattern{ 3.0f, 2.2f }; // dash / gap in stroke widths
// Extra dirty-rect padding beyond half the stroke width (anti-aliased fringe).
constexpr float kDirtyExtraPad = 6.0f;
// Below this length a line/arrow degenerates into a round dot.
constexpr float kDegenerateLength = 0.5f;
// Shift-snapping increment for Line/Arrow (15 degrees; includes every 45).
constexpr float kSnapStepRadians = std::numbers::pi_v<float> / 12.0f;

// Arrowhead proportions.
constexpr float kArrowHeadMinDips = 14.0f;
constexpr float kArrowHeadWidthFactor = 3.8f;
constexpr float kArrowHeadHalfWidthRatio = 0.55f; // half base width / head length
constexpr float kArrowShaftInsetRatio = 0.6f;     // shaft stops this far (x head length) before the tip

// Eraser cursor ring.
constexpr float kRingHaloWidth = 3.5f;
constexpr float kRingInnerWidth = 1.5f;
constexpr float kRingMinRadius = 2.0f;
constexpr float kRingPad = kRingHaloWidth + kDirtyExtraPad;

constexpr D2D1_COLOR_F kTransparent{ 0.0f, 0.0f, 0.0f, 0.0f };
constexpr D2D1_COLOR_F kRingHaloColor{ 0.0f, 0.0f, 0.0f, 0.55f };
constexpr D2D1_COLOR_F kRingInnerColor{ 1.0f, 1.0f, 1.0f, 0.95f };
constexpr D2D1_COLOR_F kWholeRingHaloColor{ 1.00f, 0.27f, 0.23f, 0.55f };
constexpr D2D1_COLOR_F kWholeRingInnerColor{ 1.00f, 0.92f, 0.91f, 0.96f };
constexpr float kWholeEraseMinRadiusDip = 6.0f;

// Virtual (software) cursor shown during scaled-sensitivity drags. It mirrors
// the system IDC_CROSS / eraser dot cursor the OS would otherwise show.
constexpr float kCrossArmDip = 9.0f;     // arm length beyond the center gap
constexpr float kCrossGapDip = 2.0f;     // empty pixels around the exact ink pixel
constexpr float kCrossOutlinePx = 1.0f;  // black rim on each side of the white core
constexpr float kEraserDotRadiusDip = 3.0f; // matches FreezeCanvas' eraser dot cursor
constexpr float kEraserDotCoreRatio = 0.6f;
constexpr float kVirtualCursorPad = 2.0f;
constexpr D2D1_COLOR_F kCursorRimColor{ 0.0f, 0.0f, 0.0f, 0.9f };
constexpr D2D1_COLOR_F kCursorCoreColor{ 1.0f, 1.0f, 1.0f, 1.0f };

// Shape endpoint / midpoint / edge snap indicator (DIP, scaled by monitor DPI).
constexpr float kSnapIndicatorRadiusDip = 5.5f;
constexpr float kSnapIndicatorMidpointRadiusDip = 6.5f;
constexpr float kSnapIndicatorEdgeRadiusDip = 4.5f;
constexpr float kSnapIndicatorRingWidthDip = 2.0f;
constexpr float kSnapIndicatorHaloWidthDip = 4.0f;
constexpr float kSnapIndicatorDotDip = 2.0f;
constexpr float kSnapSelfExcludeEps = 1e-3f;
constexpr D2D1_COLOR_F kSnapIndicatorHaloColor{ 0.0f, 0.0f, 0.0f, 0.72f };
constexpr D2D1_COLOR_F kSnapIndicatorRingColor{ 0.157f, 0.612f, 1.0f, 1.0f }; // #289CFF
constexpr D2D1_COLOR_F kSnapIndicatorDotColor{ 1.0f, 1.0f, 1.0f, 1.0f };

// Lasso selection (DIP, scaled by the monitor DPI).
constexpr float kSelectClickTravelDip = 6.0f; // drags shorter than this are clicks
constexpr float kSelectPickRadiusDip = 6.0f;  // click-select tolerance around the cursor
// The live loop keeps a vertex only where the path bends away from a straight
// chord by more than this, so even a long scribbled loop stays light to fill
// and stroke every frame (and to hit test on release) at any polling rate.
constexpr float kLassoSimplifyToleranceDip = 0.75f;
constexpr size_t kLassoMaxRun = 64; // samples one chord may absorb (bounds per-sample cost)
constexpr float kDuplicateOffsetDip = 16.0f;  // Ctrl+D / paste step
constexpr float kSelectionBoxRadiusDip = 4.0f;
constexpr float kSelectionBorderDip = 1.5f;
constexpr float kSelectionHaloDip = 3.5f;
constexpr float kSelectionCornerArmDip = 11.0f;
constexpr float kSelectionCornerWidthDip = 3.0f;
constexpr float kLassoLineDip = 1.5f;
constexpr float kSelectionTintAlpha = 0.04f; // subtle: the per-stroke aura carries the selection cue
constexpr float kLassoFillAlpha = 0.10f;
constexpr std::array<float, 2> kSelectionDashPattern{ 4.0f, 3.0f }; // lasso loop marching ants (line widths)
// Dashed selection box: phase-locked dark halo + accent dashes (equal period).
constexpr std::array<float, 2> kSelectionBoxDashPattern{ 4.5f, 4.5f };
constexpr std::array<float, 2> kSelectionBoxHaloDashPattern{
    kSelectionBoxDashPattern[0] * (kSelectionBorderDip / kSelectionHaloDip),
    kSelectionBoxDashPattern[1] * (kSelectionBorderDip / kSelectionHaloDip),
};
constexpr D2D1_COLOR_F kSelectionAccent{ 0.039f, 0.518f, 1.0f, 1.0f }; // #0A84FF
constexpr D2D1_COLOR_F kSelectionGlow{ 0.392f, 0.824f, 1.0f, 1.0f };   // #64D2FF
constexpr D2D1_COLOR_F kSelectionOutline{ 0.157f, 0.612f, 1.0f, 1.0f }; // #289CFF
constexpr D2D1_COLOR_F kSelectionHalo{ 0.0f, 0.0f, 0.0f, 0.35f };
constexpr D2D1_COLOR_F kLassoCore{ 1.0f, 1.0f, 1.0f, 0.95f };
constexpr D2D1_COLOR_F kAuraMaskColor{ 1.0f, 1.0f, 1.0f, 1.0f };
// Crisp per-stroke alpha outline around selected and live pre-selected strokes.
constexpr float kSelectionAuraOutlineDip = 3.5f;
constexpr float kSelectionAuraAlpha = 0.48f;
constexpr float kPreSelectAuraOutlineDip = 2.75f;
constexpr float kPreSelectAuraAlpha = 0.34f;
constexpr float kSelectionAuraPadDip = 5.0f; // >= kSelectionAuraOutlineDip + AA margin
constexpr float kSelectionHandleOuterDip = 11.0f;
constexpr float kSelectionHandleInnerDip = 8.0f;
constexpr float kScaleMinExtentDip = 4.0f;
constexpr float kScaleMinGeomSpan = 0.5f;
constexpr float kScaleMaxFactor = 1e5f;
// Heavy selections preview a GPU bitmap during corner scaling instead of
// re-tessellating every stroke per frame; drop always commits crisp vectors.
constexpr size_t kScaleLiveVectorMaxCost = 32;
constexpr size_t kScaleLiveVectorMaxPoints = 1200;
// A dragged group larger than this (strokes far off the canvas) is drawn
// directly each frame instead of through a cached bitmap of that size.
constexpr float kDragCacheMaxCanvasAreas = 2.0f;

// ----------------------------------------------------------------------------
// Geometry math
// ----------------------------------------------------------------------------

bool IsFreehandTool(ToolType tool) noexcept
{
    return tool == ToolType::Pen || tool == ToolType::Highlighter || tool == ToolType::Eraser;
}

bool IsShapeTool(ToolType tool) noexcept
{
    return tool == ToolType::Line || tool == ToolType::Arrow || tool == ToolType::Rectangle ||
           tool == ToolType::Ellipse;
}

bool IsBoxShapeTool(ToolType tool) noexcept
{
    return tool == ToolType::Rectangle || tool == ToolType::Ellipse;
}

bool IsSmoothingActive(const AppConfig& config, bool isStylus) noexcept
{
    const bool enabled = isStylus ? config.stylusSmoothingEnabled : config.smoothingEnabled;
    const float strength = isStylus ? config.stylusSmoothingStrength : config.smoothingStrength;
    return enabled && strength > kSmoothingOffStrength;
}

constexpr D2D1_COLOR_F WithAlpha(D2D1_COLOR_F c, float a) noexcept
{
    c.a = a;
    return c;
}

D2D1_POINT_2F Mid(D2D1_POINT_2F a, D2D1_POINT_2F b) noexcept
{
    return D2D1::Point2F((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
}

float Distance(D2D1_POINT_2F a, D2D1_POINT_2F b) noexcept
{
    return std::hypot(b.x - a.x, b.y - a.y);
}

float SanitizeScale(float dpiScale) noexcept
{
    return (dpiScale > 0.25f) ? dpiScale : 1.0f;
}

float StrokePad(float width) noexcept
{
    return std::ceil(width * 0.5f) + kDirtyExtraPad;
}

float PressureWidth(float baseWidth, float pressure) noexcept
{
    const float p = std::clamp(pressure, 0.0f, 1.0f);
    const float scale = kPressureMinScale + (kPressureMaxScale - kPressureMinScale) * std::pow(p, kPressureGamma);
    return std::max(1.0f, baseWidth * scale);
}

float EffectiveMaxWidth(float baseWidth, bool hasPressure) noexcept
{
    return hasPressure ? (baseWidth * kPressureMaxScale) : baseWidth;
}

float ArrowHeadLength(float width, float dpiScale) noexcept
{
    return std::max(kArrowHeadMinDips * SanitizeScale(dpiScale), width * kArrowHeadWidthFactor);
}

bool IsRectEmpty(const D2D1_RECT_F& r) noexcept
{
    return !(r.right > r.left && r.bottom > r.top);
}

D2D1_RECT_F UnionRect(const D2D1_RECT_F& a, const D2D1_RECT_F& b) noexcept
{
    return D2D1::RectF(std::min(a.left, b.left), std::min(a.top, b.top), std::max(a.right, b.right),
                       std::max(a.bottom, b.bottom));
}

bool RectEquals(const D2D1_RECT_F& a, const D2D1_RECT_F& b) noexcept
{
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

bool RectsIntersect(const D2D1_RECT_F& a, const D2D1_RECT_F& b) noexcept
{
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

bool IsFinitePoint(D2D1_POINT_2F pt) noexcept
{
    return std::isfinite(pt.x) && std::isfinite(pt.y);
}

// Padded bounding box of pts[lo..hi] (inclusive).
D2D1_RECT_F PointsBounds(PointSpan pts, size_t lo, size_t hi, float pad) noexcept
{
    if (pts.empty()) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    hi = std::min(hi, pts.size() - 1);
    lo = std::min(lo, hi);

    D2D1_RECT_F r = D2D1::RectF(pts[lo].x, pts[lo].y, pts[lo].x, pts[lo].y);
    for (size_t i = lo + 1; i <= hi; ++i) {
        r.left = std::min(r.left, pts[i].x);
        r.top = std::min(r.top, pts[i].y);
        r.right = std::max(r.right, pts[i].x);
        r.bottom = std::max(r.bottom, pts[i].y);
    }
    return D2D1::RectF(r.left - pad, r.top - pad, r.right + pad, r.bottom + pad);
}

// Bounds of smoothed segments [first, end) plus optional tail. Each quadratic
// segment k lies inside the convex hull of P[k-1], P[k], P[k+1].
D2D1_RECT_F SegmentBounds(PointSpan pts, size_t first, size_t end, bool tail, float pad) noexcept
{
    const size_t n = pts.size() - 1;
    const size_t lo = (first == 0) ? 0 : first - 1;
    const size_t hi = tail ? n : std::min(end, n);
    return PointsBounds(pts, lo, hi, pad);
}

D2D1_POINT_2F SnapAngle(D2D1_POINT_2F start, D2D1_POINT_2F end) noexcept
{
    const float dx = end.x - start.x;
    const float dy = end.y - start.y;
    const float len = std::hypot(dx, dy);
    if (len < kDegenerateLength) {
        return end;
    }
    const float snapped = std::round(std::atan2(dy, dx) / kSnapStepRadians) * kSnapStepRadians;
    return D2D1::Point2F(start.x + len * std::cos(snapped), start.y + len * std::sin(snapped));
}

D2D1_POINT_2F ConstrainSquare(D2D1_POINT_2F start, D2D1_POINT_2F end) noexcept
{
    const float dx = end.x - start.x;
    const float dy = end.y - start.y;
    const float side = std::max(std::fabs(dx), std::fabs(dy));
    return D2D1::Point2F(start.x + (dx < 0.0f ? -side : side), start.y + (dy < 0.0f ? -side : side));
}

D2D1_POINT_2F ResolveShapeEnd(ToolType tool, D2D1_POINT_2F start, D2D1_POINT_2F current, bool shiftHeld) noexcept
{
    if (!shiftHeld) {
        return current;
    }
    switch (tool) {
    case ToolType::Line:
    case ToolType::Arrow:
        return SnapAngle(start, current);
    case ToolType::Rectangle:
    case ToolType::Ellipse:
        return ConstrainSquare(start, current); // square / perfect circle
    case ToolType::Pen:
    case ToolType::Highlighter:
    case ToolType::Eraser:
    default:
        return current;
    }
}

struct ShapeSnapAnchor {
    D2D1_POINT_2F pt{};
    SnapKind kind = SnapKind::Endpoint;
};

// Writes the discrete snap anchor points of a completed shape stroke into `out`
// (endpoints/corners, halfway midpoints, ellipse cardinals) and returns the count.
size_t CollectShapeSnapAnchors(const Stroke& s, std::array<ShapeSnapAnchor, 8>& out) noexcept
{
    if (s.points.size() < 2) {
        return 0;
    }
    const D2D1_POINT_2F a = s.points.front();
    const D2D1_POINT_2F b = s.points.back();
    switch (s.tool) {
    case ToolType::Line:
    case ToolType::Arrow:
        out[0] = { a, SnapKind::Endpoint };
        out[1] = { b, SnapKind::Endpoint };
        out[2] = { Mid(a, b), SnapKind::Midpoint };
        return 3;
    case ToolType::Rectangle: {
        const float l = std::min(a.x, b.x);
        const float r = std::max(a.x, b.x);
        const float t = std::min(a.y, b.y);
        const float bt = std::max(a.y, b.y);
        const float cx = (l + r) * 0.5f;
        const float cy = (t + bt) * 0.5f;
        out[0] = { D2D1::Point2F(l, t), SnapKind::Endpoint };
        out[1] = { D2D1::Point2F(r, t), SnapKind::Endpoint };
        out[2] = { D2D1::Point2F(r, bt), SnapKind::Endpoint };
        out[3] = { D2D1::Point2F(l, bt), SnapKind::Endpoint };
        out[4] = { D2D1::Point2F(cx, t), SnapKind::Midpoint };
        out[5] = { D2D1::Point2F(r, cy), SnapKind::Midpoint };
        out[6] = { D2D1::Point2F(cx, bt), SnapKind::Midpoint };
        out[7] = { D2D1::Point2F(l, cy), SnapKind::Midpoint };
        return 8;
    }
    case ToolType::Ellipse: {
        const float l = std::min(a.x, b.x);
        const float r = std::max(a.x, b.x);
        const float t = std::min(a.y, b.y);
        const float bt = std::max(a.y, b.y);
        const float cx = (l + r) * 0.5f;
        const float cy = (t + bt) * 0.5f;
        out[0] = { D2D1::Point2F(cx, t), SnapKind::Endpoint };
        out[1] = { D2D1::Point2F(r, cy), SnapKind::Endpoint };
        out[2] = { D2D1::Point2F(cx, bt), SnapKind::Endpoint };
        out[3] = { D2D1::Point2F(l, cy), SnapKind::Endpoint };
        return 4;
    }
    default:
        return 0;
    }
}

D2D1_POINT_2F ClosestPointOnSegment(D2D1_POINT_2F p, D2D1_POINT_2F a, D2D1_POINT_2F b) noexcept
{
    const float vx = b.x - a.x;
    const float vy = b.y - a.y;
    const float lenSq = vx * vx + vy * vy;
    if (lenSq <= 1e-6f) {
        return a;
    }
    const float t = std::clamp(((p.x - a.x) * vx + (p.y - a.y) * vy) / lenSq, 0.0f, 1.0f);
    return D2D1::Point2F(a.x + t * vx, a.y + t * vy);
}

// Projects `p` onto the axis-aligned ellipse (cx, cy, rx, ry) using 4 Newton
// iterations on the angle parameter in the first quadrant by symmetry.
D2D1_POINT_2F ClosestPointOnEllipse(D2D1_POINT_2F p, float cx, float cy, float rx, float ry) noexcept
{
    if (rx <= 1e-3f && ry <= 1e-3f) {
        return D2D1::Point2F(cx, cy);
    }
    if (rx <= 1e-3f) {
        return D2D1::Point2F(cx, std::clamp(p.y, cy - ry, cy + ry));
    }
    if (ry <= 1e-3f) {
        return D2D1::Point2F(std::clamp(p.x, cx - rx, cx + rx), cy);
    }
    const float sx = (p.x < cx) ? -1.0f : 1.0f;
    const float sy = (p.y < cy) ? -1.0f : 1.0f;
    const float px = std::fabs(p.x - cx);
    const float py = std::fabs(p.y - cy);
    float t = (px == 0.0f && py == 0.0f) ? 0.0f : std::atan2(ry * py, rx * px);
    const float e2 = rx * rx - ry * ry;
    for (int iter = 0; iter < 4; ++iter) {
        const float ct = std::cos(t);
        const float st = std::sin(t);
        const float f = e2 * ct * st - rx * px * st + ry * py * ct;
        const float df = e2 * (ct * ct - st * st) - rx * px * ct - ry * py * st;
        if (std::fabs(df) < 1e-6f) {
            break;
        }
        t = std::clamp(t - f / df, 0.0f, std::numbers::pi_v<float> * 0.5f);
    }
    return D2D1::Point2F(cx + sx * rx * std::cos(t), cy + sy * ry * std::sin(t));
}

bool ClosestPointOnShapeEdge(const Stroke& s, D2D1_POINT_2F p, D2D1_POINT_2F& outClosest) noexcept
{
    if (s.points.size() < 2) {
        return false;
    }
    const D2D1_POINT_2F a = s.points.front();
    const D2D1_POINT_2F b = s.points.back();
    switch (s.tool) {
    case ToolType::Line:
    case ToolType::Arrow:
        outClosest = ClosestPointOnSegment(p, a, b);
        return true;
    case ToolType::Rectangle: {
        const float l = std::min(a.x, b.x);
        const float r = std::max(a.x, b.x);
        const float t = std::min(a.y, b.y);
        const float bt = std::max(a.y, b.y);
        const std::array<D2D1_POINT_2F, 4> corners{
            D2D1::Point2F(l, t),
            D2D1::Point2F(r, t),
            D2D1::Point2F(r, bt),
            D2D1::Point2F(l, bt),
        };
        float bestDistSq = std::numeric_limits<float>::max();
        D2D1_POINT_2F best{};
        for (size_t i = 0; i < 4; ++i) {
            const D2D1_POINT_2F cand = ClosestPointOnSegment(p, corners[i], corners[(i + 1) % 4]);
            const float dx = cand.x - p.x;
            const float dy = cand.y - p.y;
            const float dSq = dx * dx + dy * dy;
            if (dSq < bestDistSq) {
                bestDistSq = dSq;
                best = cand;
            }
        }
        outClosest = best;
        return true;
    }
    case ToolType::Ellipse: {
        const float l = std::min(a.x, b.x);
        const float r = std::max(a.x, b.x);
        const float t = std::min(a.y, b.y);
        const float bt = std::max(a.y, b.y);
        outClosest = ClosestPointOnEllipse(p, (l + r) * 0.5f, (t + bt) * 0.5f, (r - l) * 0.5f, (bt - t) * 0.5f);
        return true;
    }
    default:
        return false;
    }
}

// Padded bounds of a full stroke as DrawStroke() renders it. Rectangles and
// ellipses (filled or not) lie inside the box spanned by their two corners;
// arrowheads are padded around BOTH endpoints, which also covers the tail
// head of a double-headed arrow.
D2D1_RECT_F StrokeBounds(ToolType tool, float width, float dpiScale, PointSpan pts) noexcept
{
    float pad = StrokePad(width);
    if (tool == ToolType::Arrow) {
        pad += ArrowHeadLength(width, dpiScale);
    }
    return PointsBounds(pts, 0, pts.empty() ? 0 : pts.size() - 1, pad);
}

D2D1_RECT_F ComputeStrokeBounds(const Stroke& s, float dpiScale) noexcept
{
    return StrokeBounds(s.tool, EffectiveMaxWidth(s.width, !s.pressures.empty()), dpiScale, s.points);
}

// The cached commit-time bounds, or a fresh computation for a stroke that
// never went through EndStroke().
D2D1_RECT_F CachedBounds(const Stroke& s, float dpiScale) noexcept
{
    return IsRectEmpty(s.bounds) ? ComputeStrokeBounds(s, dpiScale) : s.bounds;
}

// ----------------------------------------------------------------------------
// Drawing primitives (shared by the ink layer and the live overlay)
// ----------------------------------------------------------------------------

struct DrawContext {
    ID2D1Factory* factory = nullptr;
    ID2D1RenderTarget* target = nullptr;
    ID2D1SolidColorBrush* brush = nullptr;
    ID2D1StrokeStyle* style = nullptr;       // solid, round caps / joins
    ID2D1StrokeStyle* dashedStyle = nullptr; // custom dash, round caps / joins (may be null)
    float dpiScale = 1.0f;

    ID2D1StrokeStyle* LineStyle(bool dashed) const noexcept
    {
        return (dashed && dashedStyle != nullptr) ? dashedStyle : style;
    }
};

ID2D1Factory* ResolveFactory(ID2D1Factory1* given, ID2D1RenderTarget* target, ComPtr<ID2D1Factory>& holder)
{
    if (given != nullptr) {
        return given;
    }
    if (target != nullptr) {
        target->GetFactory(&holder);
    }
    return holder.Get();
}

void DrawDot(const DrawContext& dc, D2D1_POINT_2F center, float width)
{
    const float r = width * 0.5f;
    dc.target->FillEllipse(D2D1::Ellipse(center, r, r), dc.brush);
}

void DrawRoundLine(const DrawContext& dc, D2D1_POINT_2F a, D2D1_POINT_2F b, float width,
                   ID2D1StrokeStyle* style)
{
    if (Distance(a, b) < kDegenerateLength) {
        DrawDot(dc, b, width);
        return;
    }
    dc.target->DrawLine(a, b, dc.brush, width, style);
}

// Builds the open figure for segments [first, end) of pts, plus the final
// straight tail when `tail` is set. Both modes share one segment layout, so
// incremental flushing, dirty bounds and replay work identically:
//   segment 0:      P0 -> mid(P0,P1)
//   segment i >= 1: smoothed: mid(P[i-1],P[i]) --ctrl P[i]--> mid(P[i],P[i+1])
//                   raw:      mid(P[i-1],P[i]) -> P[i] -> mid(P[i],P[i+1])
//   tail:           mid(P[n-1],P[n]) -> P[n]
// The raw layout traces the exact recorded polyline (midpoints lie on it).
HRESULT BuildSmoothedPath(ID2D1Factory* factory, bool smoothed, PointSpan pts, size_t first, size_t end, bool tail,
                          ComPtr<ID2D1PathGeometry>& geometry)
{
    if (factory == nullptr || pts.size() < 2) {
        return E_INVALIDARG;
    }
    const size_t n = pts.size() - 1;
    end = std::min(end, n);
    first = std::min(first, end);
    if (first == end && !tail) {
        return S_FALSE;
    }

    HRESULT hr = factory->CreatePathGeometry(&geometry);
    if (FAILED(hr)) {
        return hr;
    }
    ComPtr<ID2D1GeometrySink> sink;
    hr = geometry->Open(&sink);
    if (FAILED(hr)) {
        return hr;
    }

    const D2D1_POINT_2F startPt = (first == 0) ? pts[0] : Mid(pts[first - 1], pts[first]);
    sink->BeginFigure(startPt, D2D1_FIGURE_BEGIN_HOLLOW);
    for (size_t k = first; k < end; ++k) {
        if (k == 0) {
            sink->AddLine(Mid(pts[0], pts[1]));
        } else if (smoothed) {
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(pts[k], Mid(pts[k], pts[k + 1])));
        } else {
            sink->AddLine(pts[k]);
            sink->AddLine(Mid(pts[k], pts[k + 1]));
        }
    }
    if (tail) {
        sink->AddLine(pts[n]);
    }
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    return sink->Close();
}

// Draws segments [first, end) (+ tail) as one continuous geometry.
void DrawSegments(const DrawContext& dc, float width, bool smoothed, PointSpan pts, size_t first, size_t end,
                  bool tail)
{
    ComPtr<ID2D1PathGeometry> geometry;
    const HRESULT hr = BuildSmoothedPath(dc.factory, smoothed, pts, first, end, tail, geometry);
    if (hr == S_OK && geometry) {
        dc.target->DrawGeometry(geometry.Get(), dc.brush, width, dc.style);
    } else if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: BuildSmoothedPath", hr);
    }
}

struct PressureSample {
    D2D1_POINT_2F pt;
    float r; // radius in physical pixels
};

// Samples segments [first, end) (+ optional tail) of a pressure stroke along
// BuildSmoothedPath's exact segment layout, so incremental flushing, dirty
// bounds and replay all agree. Consecutive samples are joined by tapered
// pieces, so they only need to follow the curve, not overlap densely.
void BuildPressureSamples(float baseWidth, bool smoothed, PointSpan pts, PressureSpan pressures, size_t first,
                          size_t end, bool tail, std::vector<PressureSample>& samples)
{
    samples.clear();
    if (pts.size() < 2 || pressures.size() != pts.size()) {
        return;
    }
    const size_t n = pts.size() - 1;
    end = std::min(end, n);
    first = std::min(first, end);
    if (first == end && !tail) {
        return;
    }
    samples.reserve((end - first + 2) * 3);
    using Sample = PressureSample;

    const auto rad = [baseWidth](float p) noexcept { return PressureWidth(baseWidth, p) * 0.5f; };
    const auto pushSample = [&samples](D2D1_POINT_2F pt, float r) {
        if (!samples.empty() && Distance(samples.back().pt, pt) < 0.25f &&
            std::fabs(samples.back().r - r) < 0.1f) {
            return;
        }
        samples.push_back(Sample{ pt, r });
    };

    if (first == 0) {
        pushSample(pts[0], rad(pressures[0]));
    } else {
        pushSample(Mid(pts[first - 1], pts[first]), rad(0.5f * (pressures[first - 1] + pressures[first])));
    }

    for (size_t k = first; k < end; ++k) {
        if (k == 0) {
            pushSample(Mid(pts[0], pts[1]), rad(0.5f * (pressures[0] + pressures[1])));
        } else if (smoothed) {
            const D2D1_POINT_2F p0 = Mid(pts[k - 1], pts[k]);
            const D2D1_POINT_2F p1 = pts[k];
            const D2D1_POINT_2F p2 = Mid(pts[k], pts[k + 1]);
            const float pr0 = 0.5f * (pressures[k - 1] + pressures[k]);
            const float pr1 = pressures[k];
            const float pr2 = 0.5f * (pressures[k] + pressures[k + 1]);
            // A piece is a straight tapered capsule with round ends, so a
            // step of about one radius already reads as a smooth curve.
            const float chord = Distance(p0, p1) + Distance(p1, p2);
            const float maxR = std::max(rad(pr0), std::max(rad(pr1), rad(pr2)));
            const int steps = std::clamp(static_cast<int>(std::ceil(chord / std::max(2.5f, maxR * 0.9f))), 2, 6);
            for (int step = 1; step <= steps; ++step) {
                const float t = static_cast<float>(step) / static_cast<float>(steps);
                const float inv = 1.0f - t;
                const D2D1_POINT_2F q = D2D1::Point2F(inv * inv * p0.x + 2.0f * inv * t * p1.x + t * t * p2.x,
                                                      inv * inv * p0.y + 2.0f * inv * t * p1.y + t * t * p2.y);
                const float pr = inv * inv * pr0 + 2.0f * inv * t * pr1 + t * t * pr2;
                pushSample(q, rad(pr));
            }
        } else {
            pushSample(pts[k], rad(pressures[k]));
            pushSample(Mid(pts[k], pts[k + 1]), rad(0.5f * (pressures[k] + pressures[k + 1])));
        }
    }
    if (tail) {
        pushSample(pts[n], rad(pressures[n]));
    }
}

// Variable-width (Windows Ink pressure) rendering as cheap analytic pieces: a
// disc at every sample plus a flat-capped line of the mean width between
// consecutive samples, i.e. a chain of tapered capsules.
//
// This replaced a single WINDING-union path of every disc and bridge: D2D had
// to compute that union's self-intersections on the CPU, costing ~90 ms per
// 250-point stroke (37 s to replay a dense drawing, which froze every erase /
// undo). Pieces are O(samples) with no intersection work. Overlapping pieces
// only double-blend anti-aliased edge pixels, which is invisible for opaque
// ink and the eraser; translucent strokes go through an opacity layer
// (DrawFreehand) so overlaps never darken.
void DrawPressureSegments(const DrawContext& dc, float baseWidth, bool smoothed, PointSpan pts, PressureSpan pressures,
                          size_t first, size_t end, bool tail, float extraRadius = 0.0f)
{
    if (pressures.size() != pts.size() || pressures.empty()) {
        DrawSegments(dc, baseWidth + 2.0f * extraRadius, smoothed, pts, first, end, tail);
        return;
    }
    thread_local std::vector<PressureSample> samples; // reused: no per-frame allocation
    BuildPressureSamples(baseWidth, smoothed, pts, pressures, first, end, tail, samples);
    if (samples.empty()) {
        return;
    }
    const float r0 = samples[0].r + extraRadius;
    dc.target->FillEllipse(D2D1::Ellipse(samples[0].pt, r0, r0), dc.brush);
    for (size_t i = 1; i < samples.size(); ++i) {
        const PressureSample& a = samples[i - 1];
        const PressureSample& b = samples[i];
        if (Distance(a.pt, b.pt) > 0.05f) {
            dc.target->DrawLine(a.pt, b.pt, dc.brush, (a.r + b.r) + 2.0f * extraRadius, nullptr); // flat caps
        }
        const float rb = b.r + extraRadius;
        dc.target->FillEllipse(D2D1::Ellipse(b.pt, rb, rb), dc.brush);
    }
}

// Runs `draw` so that everything it paints composites as ONE surface at
// `opacity` (the brush is opaque inside), giving self-overlapping translucent
// strokes a uniform tint. Falls back to direct drawing without a layer.
template <typename DrawFn>
void WithOpacityLayer(const DrawContext& dc, float opacity, const D2D1_RECT_F& bounds, DrawFn&& draw)
{
    // Opaque ink needs no layer; nor does the eraser (alpha 0, COPY blend).
    ComPtr<ID2D1DeviceContext> context;
    if (opacity >= 0.999f || opacity <= 0.001f || FAILED(dc.target->QueryInterface(IID_PPV_ARGS(&context)))) {
        draw();
        return;
    }
    const D2D1_COLOR_F color = dc.brush->GetColor();
    context->PushLayer(D2D1::LayerParameters1(bounds, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                              D2D1::IdentityMatrix(), opacity, nullptr, D2D1_LAYER_OPTIONS1_NONE),
                       nullptr);
    dc.brush->SetColor(D2D1::ColorF(color.r, color.g, color.b, 1.0f));
    draw();
    dc.brush->SetColor(color);
    context->PopLayer();
}

void DrawFreehand(const DrawContext& dc, float width, bool smoothed, PointSpan pts, PressureSpan pressures = {},
                  float extraRadius = 0.0f)
{
    if (pts.empty()) {
        return;
    }
    const bool hasPressure = !pressures.empty() && pressures.size() == pts.size();
    if (pts.size() == 1) {
        DrawDot(dc, pts[0], (hasPressure ? PressureWidth(width, pressures[0]) : width) + 2.0f * extraRadius);
        return;
    }
    if (hasPressure) {
        const bool straight = pts.size() == 2;
        const D2D1_RECT_F bounds =
            PointsBounds(pts, 0, pts.size() - 1, StrokePad(EffectiveMaxWidth(width, true) + 2.0f * extraRadius));
        WithOpacityLayer(dc, dc.brush->GetColor().a, bounds, [&] {
            DrawPressureSegments(dc, width, straight ? false : smoothed, pts, pressures, 0, pts.size() - 1, true,
                                 extraRadius);
        });
        return;
    }
    const float expandedWidth = width + 2.0f * extraRadius;
    if (pts.size() == 2) {
        DrawRoundLine(dc, pts[0], pts[1], expandedWidth, dc.style);
        return;
    }
    DrawSegments(dc, expandedWidth, smoothed, pts, 0, pts.size() - 1, true);
}

D2D1_RECT_F PadPoint(D2D1_POINT_2F pt, float pad) noexcept
{
    return D2D1::RectF(pt.x - pad, pt.y - pad, pt.x + pad, pt.y + pad);
}

// Draws only the runs of freehand pieces whose bounds (padded by max stroke
// radius) intersect `clipRect`, extending each run by one piece on each side so
// joins and round caps inside `clipRect` are identical to DrawFreehand(). All
// visible non-pressure runs share one PathGeometry so translucent self-overlaps
// composite uniformly without O(N) tessellation per frame on long strokes.
void DrawFreehandClipped(const DrawContext& dc, float width, bool smoothed, PointSpan pts, PressureSpan pressures,
                         const D2D1_RECT_F* clipRect)
{
    if (clipRect == nullptr || pts.size() <= 2) {
        DrawFreehand(dc, width, smoothed, pts, pressures);
        return;
    }
    const bool hasPressure = !pressures.empty() && pressures.size() == pts.size();
    const float pad = StrokePad(EffectiveMaxWidth(width, hasPressure));
    const D2D1_RECT_F cull = D2D1::RectF(clipRect->left - pad, clipRect->top - pad,
                                         clipRect->right + pad, clipRect->bottom + pad);
    const size_t n = pts.size() - 1;

    const auto hits2 = [&cull](D2D1_POINT_2F a, D2D1_POINT_2F b) noexcept {
        return std::max(a.x, b.x) >= cull.left && std::min(a.x, b.x) <= cull.right &&
               std::max(a.y, b.y) >= cull.top && std::min(a.y, b.y) <= cull.bottom;
    };
    const auto hits3 = [&cull](D2D1_POINT_2F a, D2D1_POINT_2F b, D2D1_POINT_2F c) noexcept {
        return std::max(a.x, std::max(b.x, c.x)) >= cull.left && std::min(a.x, std::min(b.x, c.x)) <= cull.right &&
               std::max(a.y, std::max(b.y, c.y)) >= cull.top && std::min(a.y, std::min(b.y, c.y)) <= cull.bottom;
    };

    thread_local std::vector<std::pair<size_t, size_t>> runs;
    runs.clear();
    for (size_t k = 0; k <= n; ++k) {
        bool hit = false;
        if (k == 0) {
            hit = hits2(pts[0], Mid(pts[0], pts[1]));
        } else if (k < n) {
            hit = hits3(Mid(pts[k - 1], pts[k]), pts[k], Mid(pts[k], pts[k + 1]));
        } else {
            hit = hits2(Mid(pts[n - 1], pts[n]), pts[n]);
        }
        if (!hit) {
            continue;
        }
        const size_t lo = (k > 0) ? (k - 1) : 0;
        const size_t hi = std::min(k + 1, n);
        if (!runs.empty() && lo <= runs.back().second + 1) {
            runs.back().second = std::max(runs.back().second, hi);
        } else {
            runs.emplace_back(lo, hi);
        }
    }
    if (runs.empty()) {
        return;
    }

    if (hasPressure) {
        WithOpacityLayer(dc, dc.brush->GetColor().a, *clipRect, [&] {
            for (const auto& [runLo, runHi] : runs) {
                const size_t first = runLo;
                const size_t end = std::min(runHi + 1, n);
                const bool hasTail = (runHi == n);
                DrawPressureSegments(dc, width, smoothed, pts, pressures, first, end, hasTail);
            }
        });
        return;
    }

    if (dc.factory == nullptr) {
        return;
    }
    ComPtr<ID2D1PathGeometry> geometry;
    HRESULT hr = dc.factory->CreatePathGeometry(&geometry);
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: DrawFreehandClipped CreatePathGeometry", hr);
        return;
    }
    ComPtr<ID2D1GeometrySink> sink;
    hr = geometry->Open(&sink);
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: DrawFreehandClipped Open", hr);
        return;
    }
    for (const auto& [runLo, runHi] : runs) {
        const size_t first = runLo;
        const size_t end = std::min(runHi + 1, n);
        const bool hasTail = (runHi == n);
        const D2D1_POINT_2F startPt = (first == 0) ? pts[0] : Mid(pts[first - 1], pts[first]);
        sink->BeginFigure(startPt, D2D1_FIGURE_BEGIN_HOLLOW);
        for (size_t k = first; k < end; ++k) {
            if (k == 0) {
                sink->AddLine(Mid(pts[0], pts[1]));
            } else if (smoothed) {
                sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(pts[k], Mid(pts[k], pts[k + 1])));
            } else {
                sink->AddLine(pts[k]);
                sink->AddLine(Mid(pts[k], pts[k + 1]));
            }
        }
        if (hasTail) {
            sink->AddLine(pts[n]);
        }
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
    }
    hr = sink->Close();
    if (SUCCEEDED(hr)) {
        dc.target->DrawGeometry(geometry.Get(), dc.brush, width, dc.style);
    } else {
        DebugLogHr(L"StrokeEngine: DrawFreehandClipped Close", hr);
    }
}

// Arrowhead triangle {tip, left, right} pointing along the unit vector (ux, uy).
std::array<D2D1_POINT_2F, 3> ArrowHeadTriangle(D2D1_POINT_2F tip, float ux, float uy, float headLen) noexcept
{
    const float halfBase = headLen * kArrowHeadHalfWidthRatio;
    const D2D1_POINT_2F base = D2D1::Point2F(tip.x - ux * headLen, tip.y - uy * headLen);
    return { tip, D2D1::Point2F(base.x - uy * halfBase, base.y + ux * halfBase),
             D2D1::Point2F(base.x + uy * halfBase, base.y - ux * halfBase) };
}

// Head length of an arrow whose shaft is `len` long; two heads share the
// length so they never overlap on a short arrow.
float ClampedArrowHeadLength(float width, float dpiScale, float len, bool doubleHeaded) noexcept
{
    return std::min(ArrowHeadLength(width, dpiScale), doubleHeaded ? len * 0.5f : len);
}

// Solid filled arrowhead whose tip sits at `tip`, pointing along (ux, uy).
void DrawArrowHead(const DrawContext& dc, float width, D2D1_POINT_2F tip, float ux, float uy, float headLen,
                   float extraRadius = 0.0f)
{
    if (dc.factory == nullptr) {
        return;
    }
    const auto [apex, left, right] = ArrowHeadTriangle(tip, ux, uy, headLen);

    ComPtr<ID2D1PathGeometry> head;
    HRESULT hr = dc.factory->CreatePathGeometry(&head);
    ComPtr<ID2D1GeometrySink> sink;
    if (SUCCEEDED(hr)) {
        hr = head->Open(&sink);
    }
    if (SUCCEEDED(hr)) {
        sink->BeginFigure(apex, D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(left);
        sink->AddLine(right);
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        hr = sink->Close();
    }
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: arrowhead geometry", hr);
        return;
    }
    dc.target->FillGeometry(head.Get(), dc.brush);
    // Thin round-joined outline (always solid): crisp but slightly softened corners.
    dc.target->DrawGeometry(head.Get(), dc.brush, std::max(1.0f, width * 0.35f) + 2.0f * extraRadius, dc.style);
}

void DrawArrow(const DrawContext& dc, float width, D2D1_POINT_2F start, D2D1_POINT_2F tip, bool doubleHeaded,
               ID2D1StrokeStyle* shaftStyle, float extraRadius = 0.0f)
{
    const float dx = tip.x - start.x;
    const float dy = tip.y - start.y;
    const float len = std::hypot(dx, dy);
    if (len < kDegenerateLength) {
        DrawDot(dc, tip, width + 2.0f * extraRadius);
        return;
    }
    const float ux = dx / len;
    const float uy = dy / len;
    const float headLen = ClampedArrowHeadLength(width, dc.dpiScale, len, doubleHeaded);

    // The shaft stops well inside each head so its round caps never poke past
    // either tip (the inset is >= 2.28 x width, the cap only 0.5 x width).
    const float inset = headLen * kArrowShaftInsetRatio;
    const float shaftFrom = doubleHeaded ? inset : 0.0f;
    const float shaftTo = len - inset;
    if (shaftTo - shaftFrom > kDegenerateLength) {
        const D2D1_POINT_2F a = D2D1::Point2F(start.x + ux * shaftFrom, start.y + uy * shaftFrom);
        const D2D1_POINT_2F b = D2D1::Point2F(start.x + ux * shaftTo, start.y + uy * shaftTo);
        dc.target->DrawLine(a, b, dc.brush, width + 2.0f * extraRadius, shaftStyle);
    }

    DrawArrowHead(dc, width, tip, ux, uy, headLen, extraRadius);
    if (doubleHeaded) {
        DrawArrowHead(dc, width, start, -ux, -uy, headLen, extraRadius);
    }
}

D2D1_RECT_F NormalizedRect(D2D1_POINT_2F a, D2D1_POINT_2F b) noexcept
{
    return D2D1::RectF(std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y));
}

// Rectangle (sharp or rounded), optional translucent fill under the outline.
void DrawRectangleShape(const DrawContext& dc, const Stroke& s, D2D1_POINT_2F a, D2D1_POINT_2F b,
                        ID2D1StrokeStyle* outlineStyle, bool opaqueMask = false, float extraRadius = 0.0f)
{
    const D2D1_RECT_F rect = NormalizedRect(a, b);
    const bool rounded = s.cornerRadius > kMinCornerRadius;
    const float radius =
        rounded ? std::min(s.cornerRadius, std::min(rect.right - rect.left, rect.bottom - rect.top) * 0.5f) : 0.0f;
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, radius, radius);
    const float outlineWidth = s.width + 2.0f * extraRadius;

    if (s.filled) {
        dc.brush->SetColor(opaqueMask ? kAuraMaskColor : WithAlpha(s.color, s.fillAlpha));
        if (rounded) {
            dc.target->FillRoundedRectangle(rr, dc.brush);
        } else {
            dc.target->FillRectangle(rect, dc.brush);
        }
        dc.brush->SetColor(opaqueMask ? kAuraMaskColor : s.color);
    }
    if (rounded) {
        // D2D strokes rounded rectangles differently when an axis-aligned clip
        // is active (measured: edge pixels off by up to 177/255), which left
        // notches after every region replay. The widened outline is a plain
        // fill, and fills rasterize identically with or without a clip.
        ComPtr<ID2D1RoundedRectangleGeometry> shape;
        ComPtr<ID2D1PathGeometry> outline;
        ComPtr<ID2D1GeometrySink> sink;
        HRESULT hr = dc.factory ? dc.factory->CreateRoundedRectangleGeometry(rr, &shape) : E_POINTER;
        if (SUCCEEDED(hr)) {
            hr = dc.factory->CreatePathGeometry(&outline);
        }
        if (SUCCEEDED(hr)) {
            hr = outline->Open(&sink);
        }
        if (SUCCEEDED(hr)) {
            sink->SetFillMode(D2D1_FILL_MODE_WINDING);
            hr = shape->Widen(outlineWidth, outlineStyle, nullptr, D2D1_DEFAULT_FLATTENING_TOLERANCE, sink.Get());
            const HRESULT closeHr = sink->Close();
            hr = SUCCEEDED(hr) ? closeHr : hr;
        }
        if (SUCCEEDED(hr)) {
            dc.target->FillGeometry(outline.Get(), dc.brush);
        } else {
            dc.target->DrawRoundedRectangle(rr, dc.brush, outlineWidth, outlineStyle);
        }
    } else {
        dc.target->DrawRectangle(rect, dc.brush, outlineWidth, outlineStyle);
    }
}

// Ellipse inscribed in the box spanned by a and b, optional translucent fill.
void DrawEllipseShape(const DrawContext& dc, const Stroke& s, D2D1_POINT_2F a, D2D1_POINT_2F b,
                      ID2D1StrokeStyle* outlineStyle, bool opaqueMask = false, float extraRadius = 0.0f)
{
    const D2D1_POINT_2F center = Mid(a, b);
    const float rx = std::fabs(b.x - a.x) * 0.5f;
    const float ry = std::fabs(b.y - a.y) * 0.5f;
    const float outlineWidth = s.width + 2.0f * extraRadius;
    if (rx < kDegenerateLength && ry < kDegenerateLength) {
        DrawDot(dc, center, outlineWidth);
        return;
    }
    const D2D1_ELLIPSE ellipse = D2D1::Ellipse(center, rx, ry);
    if (s.filled) {
        dc.brush->SetColor(opaqueMask ? kAuraMaskColor : WithAlpha(s.color, s.fillAlpha));
        dc.target->FillEllipse(ellipse, dc.brush);
        dc.brush->SetColor(opaqueMask ? kAuraMaskColor : s.color);
    }
    dc.target->DrawEllipse(ellipse, dc.brush, outlineWidth, outlineStyle);
}

// Renders one complete stroke (any tool) using ONLY the stroke's own stored
// style, so replayed strokes never pick up later AppConfig changes. `pts`
// overrides s.points (live shape / straight-line / scaled previews pass custom points).
// `opaqueMask` + `extraRadius` render an expanded white silhouette for outlines.
void DrawStroke(const DrawContext& dc, const Stroke& s, PointSpan pts, bool opaqueMask = false,
                float extraRadius = 0.0f, bool allowPressure = false)
{
    if (pts.empty()) {
        return;
    }
    dc.brush->SetColor(opaqueMask ? kAuraMaskColor : s.color);
    ComPtr<ID2D1StrokeStyle> scaledDash;
    ID2D1StrokeStyle* lineStyle = dc.LineStyle(s.dashed);
    if (s.dashed && extraRadius > 0.0f && dc.factory != nullptr && s.width > 0.0f) {
        // D2D multiplies dash lengths by stroke width: scale the pattern so each
        // expanded dash stays phase-locked with the original stroke's dashes.
        const float ratio = s.width / (s.width + 2.0f * extraRadius);
        const std::array<float, 2> scaled{ kDashPattern[0] * ratio, kDashPattern[1] * ratio };
        const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND, 10.0f,
            D2D1_DASH_STYLE_CUSTOM, 0.0f);
        if (SUCCEEDED(dc.factory->CreateStrokeStyle(props, scaled.data(), static_cast<UINT32>(scaled.size()),
                                                    &scaledDash))) {
            lineStyle = scaledDash.Get();
        }
    }

    switch (s.tool) {
    case ToolType::Pen:
    case ToolType::Highlighter:
    case ToolType::Eraser:
        DrawFreehand(dc, s.width, s.smoothed, pts,
                     (allowPressure && !s.pressures.empty() && s.pressures.size() == pts.size())
                         ? PressureSpan(s.pressures)
                         : PressureSpan{},
                     extraRadius);
        break;
    case ToolType::Line:
        DrawRoundLine(dc, pts.front(), pts.back(), s.width + 2.0f * extraRadius, lineStyle);
        break;
    case ToolType::Arrow:
        DrawArrow(dc, s.width, pts.front(), pts.back(), s.doubleArrow, lineStyle, extraRadius);
        break;
    case ToolType::Rectangle:
        DrawRectangleShape(dc, s, pts.front(), pts.back(), lineStyle, opaqueMask, extraRadius);
        break;
    case ToolType::Ellipse:
        DrawEllipseShape(dc, s, pts.front(), pts.back(), lineStyle, opaqueMask, extraRadius);
        break;
    default:
        break;
    }
}

void DrawStroke(const DrawContext& dc, const Stroke& s, bool opaqueMask = false, float extraRadius = 0.0f)
{
    DrawStroke(dc, s, s.points, opaqueMask, extraRadius, /*allowPressure=*/true);
}

// Composites a crisp, uniform-opacity alpha outline from an expanded stroke
// silhouette and the original silhouette: fills with `outlineColor`, masks to
// `expandedBitmap` (DESTINATION_IN), and punches out `maskBitmap`
// (DESTINATION_OUT) so ink colors stay pure and overlapping strokes never seam.
bool RenderAlphaOutlineFromMasks(ID2D1BitmapRenderTarget* auraTarget, ID2D1Bitmap* expandedBitmap,
                                 ID2D1Bitmap* maskBitmap, const D2D1_COLOR_F& outlineColor,
                                 const D2D1_RECT_F* clipRect)
{
    ComPtr<ID2D1DeviceContext> ctx;
    if (FAILED(auraTarget->QueryInterface(IID_PPV_ARGS(&ctx))) || !ctx) {
        return false;
    }
    ComPtr<ID2D1SolidColorBrush> brush;
    HRESULT hr = ctx->CreateSolidColorBrush(outlineColor, &brush);
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: CreateSolidColorBrush (selection outline)", hr);
        return false;
    }
    const D2D1_SIZE_U px = auraTarget->GetPixelSize();
    const D2D1_RECT_F fillRect =
        clipRect ? *clipRect : D2D1::RectF(0.0f, 0.0f, static_cast<float>(px.width), static_cast<float>(px.height));

    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    ctx->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    ctx->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    ctx->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);

    ctx->BeginDraw();
    if (clipRect != nullptr) {
        ctx->PushAxisAlignedClip(*clipRect, D2D1_ANTIALIAS_MODE_ALIASED);
    }
    ctx->Clear(kTransparent);
    ctx->FillRectangle(fillRect, brush.Get());
    ctx->DrawImage(expandedBitmap, nullptr, nullptr, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                   D2D1_COMPOSITE_MODE_DESTINATION_IN);
    ctx->DrawImage(maskBitmap, nullptr, nullptr, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                   D2D1_COMPOSITE_MODE_DESTINATION_OUT);
    if (clipRect != nullptr) {
        ctx->PopAxisAlignedClip();
    }
    hr = ctx->EndDraw();
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: EndDraw (selection outline)", hr);
        return false;
    }
    return true;
}

// Pixel-snapped crosshair layout around the pixel nearest to `pos`. All edges
// fall on whole pixels, so the aliased rectangles render razor sharp.
struct CrosshairLayout {
    std::array<D2D1_RECT_F, 4> arms{}; // white core: left, right, top, bottom
    D2D1_RECT_F bounds{};              // everything drawn, including the rim
};

CrosshairLayout ComputeCrosshairLayout(D2D1_POINT_2F pos, float dpiScale) noexcept
{
    const float scale = SanitizeScale(dpiScale);
    const float arm = std::max(4.0f, std::round(kCrossArmDip * scale));
    const float gap = std::max(1.0f, std::round(kCrossGapDip * scale));
    const float thickness = std::max(1.0f, std::floor(scale));
    const float half = std::floor((thickness - 1.0f) * 0.5f);

    // The core band covers the ink pixel: pixel N spans [N, N + 1).
    const float bandLeft = std::round(pos.x) - half;
    const float bandTop = std::round(pos.y) - half;
    const float bandRight = bandLeft + thickness;
    const float bandBottom = bandTop + thickness;

    CrosshairLayout layout;
    layout.arms[0] = D2D1::RectF(bandLeft - gap - arm, bandTop, bandLeft - gap, bandBottom);
    layout.arms[1] = D2D1::RectF(bandRight + gap, bandTop, bandRight + gap + arm, bandBottom);
    layout.arms[2] = D2D1::RectF(bandLeft, bandTop - gap - arm, bandRight, bandTop - gap);
    layout.arms[3] = D2D1::RectF(bandLeft, bandBottom + gap, bandRight, bandBottom + gap + arm);

    const float reach = gap + arm + kCrossOutlinePx + kVirtualCursorPad;
    layout.bounds = D2D1::RectF(bandLeft - reach, bandTop - reach, bandRight + reach, bandBottom + reach);
    return layout;
}

D2D1_RECT_F Inflate(const D2D1_RECT_F& r, float d) noexcept
{
    return D2D1::RectF(r.left - d, r.top - d, r.right + d, r.bottom + d);
}

float EraserDotRadius(float dpiScale) noexcept
{
    return std::max(2.0f, kEraserDotRadiusDip * SanitizeScale(dpiScale));
}

bool AnyDashed(const std::vector<Stroke>& strokes) noexcept
{
    return std::any_of(strokes.begin(), strokes.end(), [](const Stroke& s) { return s.dashed; });
}

// ----------------------------------------------------------------------------
// Whole-stroke eraser hit testing
// ----------------------------------------------------------------------------

float PointToSegmentDistSq(D2D1_POINT_2F p, D2D1_POINT_2F a, D2D1_POINT_2F b) noexcept
{
    const float abx = b.x - a.x;
    const float aby = b.y - a.y;
    const float lenSq = abx * abx + aby * aby;
    if (lenSq <= 1e-6f) {
        const float dx = p.x - a.x;
        const float dy = p.y - a.y;
        return dx * dx + dy * dy;
    }
    const float t = std::clamp(((p.x - a.x) * abx + (p.y - a.y) * aby) / lenSq, 0.0f, 1.0f);
    const float dx = p.x - (a.x + abx * t);
    const float dy = p.y - (a.y + aby * t);
    return dx * dx + dy * dy;
}

float Cross2D(D2D1_POINT_2F a, D2D1_POINT_2F b, D2D1_POINT_2F c) noexcept
{
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

bool SegmentsIntersect(D2D1_POINT_2F a0, D2D1_POINT_2F a1, D2D1_POINT_2F b0, D2D1_POINT_2F b1) noexcept
{
    const float d1 = Cross2D(b0, b1, a0);
    const float d2 = Cross2D(b0, b1, a1);
    const float d3 = Cross2D(a0, a1, b0);
    const float d4 = Cross2D(a0, a1, b1);
    if (((d1 > 0.0f && d2 < 0.0f) || (d1 < 0.0f && d2 > 0.0f)) &&
        ((d3 > 0.0f && d4 < 0.0f) || (d3 < 0.0f && d4 > 0.0f))) {
        return true;
    }
    return false;
}

float SegmentToSegmentDistSq(D2D1_POINT_2F a0, D2D1_POINT_2F a1, D2D1_POINT_2F b0, D2D1_POINT_2F b1) noexcept
{
    if (SegmentsIntersect(a0, a1, b0, b1)) {
        return 0.0f;
    }
    const float d0 = PointToSegmentDistSq(a0, b0, b1);
    const float d1 = PointToSegmentDistSq(a1, b0, b1);
    const float d2 = PointToSegmentDistSq(b0, a0, a1);
    const float d3 = PointToSegmentDistSq(b1, a0, a1);
    return std::min(std::min(d0, d1), std::min(d2, d3));
}

bool PointInTriangle(D2D1_POINT_2F p, D2D1_POINT_2F a, D2D1_POINT_2F b, D2D1_POINT_2F c) noexcept
{
    const float c1 = Cross2D(a, b, p);
    const float c2 = Cross2D(b, c, p);
    const float c3 = Cross2D(c, a, p);
    const bool hasNeg = (c1 < 0.0f) || (c2 < 0.0f) || (c3 < 0.0f);
    const bool hasPos = (c1 > 0.0f) || (c2 > 0.0f) || (c3 > 0.0f);
    return !(hasNeg && hasPos);
}

bool SegmentHitsTriangle(D2D1_POINT_2F p0, D2D1_POINT_2F p1, D2D1_POINT_2F a, D2D1_POINT_2F b, D2D1_POINT_2F c,
                         float radiusSq) noexcept
{
    if (PointInTriangle(p0, a, b, c) || PointInTriangle(p1, a, b, c)) {
        return true;
    }
    return SegmentToSegmentDistSq(p0, p1, a, b) <= radiusSq ||
           SegmentToSegmentDistSq(p0, p1, b, c) <= radiusSq ||
           SegmentToSegmentDistSq(p0, p1, c, a) <= radiusSq;
}

float SignedDistRoundedRect(D2D1_POINT_2F q, const D2D1_RECT_F& rect, float radius) noexcept
{
    const float cx = (rect.left + rect.right) * 0.5f;
    const float cy = (rect.top + rect.bottom) * 0.5f;
    const float hx = std::max(0.0f, (rect.right - rect.left) * 0.5f);
    const float hy = std::max(0.0f, (rect.bottom - rect.top) * 0.5f);
    const float r = std::clamp(radius, 0.0f, std::min(hx, hy));
    const float qx = std::fabs(q.x - cx) - (hx - r);
    const float qy = std::fabs(q.y - cy) - (hy - r);
    const float outside = std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f));
    const float inside = std::min(std::max(qx, qy), 0.0f);
    return outside + inside - r;
}

D2D1_POINT_2F EvalQuadratic(D2D1_POINT_2F p0, D2D1_POINT_2F ctrl, D2D1_POINT_2F p1, float t) noexcept
{
    const float inv = 1.0f - t;
    return D2D1::Point2F(inv * inv * p0.x + 2.0f * inv * t * ctrl.x + t * t * p1.x,
                         inv * inv * p0.y + 2.0f * inv * t * ctrl.y + t * t * p1.y);
}

bool HitTestStroke(const Stroke& s, D2D1_POINT_2F a, D2D1_POINT_2F b, float eraserRadius, float dpiScale) noexcept
{
    if (s.tool == ToolType::Eraser || s.points.empty()) {
        return false;
    }

    const float effectiveWidth = EffectiveMaxWidth(s.width, !s.pressures.empty());
    const float hitRadius = eraserRadius + effectiveWidth * 0.5f;
    const float hitRadiusSq = hitRadius * hitRadius;

    // Fast AABB rejection before detailed geometry checks.
    const D2D1_RECT_F segBox = D2D1::RectF(std::min(a.x, b.x) - eraserRadius, std::min(a.y, b.y) - eraserRadius,
                                           std::max(a.x, b.x) + eraserRadius, std::max(a.y, b.y) + eraserRadius);
    const D2D1_RECT_F strokeBox = CachedBounds(s, dpiScale); // O(1): never rescans every point
    if (segBox.right < strokeBox.left || segBox.left > strokeBox.right ||
        segBox.bottom < strokeBox.top || segBox.top > strokeBox.bottom) {
        return false;
    }

    const auto& pts = s.points;
    if (pts.size() == 1) {
        return PointToSegmentDistSq(pts[0], a, b) <= hitRadiusSq;
    }

    if (s.tool == ToolType::Line) {
        return SegmentToSegmentDistSq(a, b, pts[0], pts[1]) <= hitRadiusSq;
    }

    if (s.tool == ToolType::Arrow) {
        const D2D1_POINT_2F start = pts[0];
        const D2D1_POINT_2F tip = pts[1];
        if (SegmentToSegmentDistSq(a, b, start, tip) <= hitRadiusSq) {
            return true;
        }
        const float dx = tip.x - start.x;
        const float dy = tip.y - start.y;
        const float len = std::hypot(dx, dy);
        if (len >= kDegenerateLength) {
            const float ux = dx / len;
            const float uy = dy / len;
            const float headLen = ClampedArrowHeadLength(s.width, dpiScale, len, s.doubleArrow);
            const auto testHead = [&](D2D1_POINT_2F hTip, float hx, float hy) {
                const auto [apex, left, right] = ArrowHeadTriangle(hTip, hx, hy, headLen);
                return SegmentHitsTriangle(a, b, apex, left, right, hitRadiusSq);
            };
            if (testHead(tip, ux, uy)) {
                return true;
            }
            if (s.doubleArrow && testHead(start, -ux, -uy)) {
                return true;
            }
        }
        return false;
    }

    if (s.tool == ToolType::Rectangle) {
        const D2D1_RECT_F rect = NormalizedRect(pts[0], pts[1]);
        const float radius = (s.cornerRadius >= kMinCornerRadius) ? s.cornerRadius : 0.0f;
        const float segLen = Distance(a, b);
        const float step = std::max(4.0f, hitRadius * 0.5f);
        const int samples = std::max(1, static_cast<int>(std::ceil(segLen / step)));
        for (int i = 0; i <= samples; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(samples);
            const D2D1_POINT_2F q = D2D1::Point2F(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t);
            const float sd = SignedDistRoundedRect(q, rect, radius);
            if (s.filled ? (sd <= hitRadius) : (std::fabs(sd) <= hitRadius)) {
                return true;
            }
        }
        return false;
    }

    if (s.tool == ToolType::Ellipse) {
        const D2D1_RECT_F rect = NormalizedRect(pts[0], pts[1]);
        const float cx = (rect.left + rect.right) * 0.5f;
        const float cy = (rect.top + rect.bottom) * 0.5f;
        const float rx = (rect.right - rect.left) * 0.5f;
        const float ry = (rect.bottom - rect.top) * 0.5f;
        if (rx < kDegenerateLength || ry < kDegenerateLength) {
            return SegmentToSegmentDistSq(a, b, pts[0], pts[1]) <= hitRadiusSq;
        }
        const float segLen = Distance(a, b);
        const float step = std::max(4.0f, hitRadius * 0.5f);
        const int samples = std::max(1, static_cast<int>(std::ceil(segLen / step)));
        for (int i = 0; i <= samples; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(samples);
            const D2D1_POINT_2F q = D2D1::Point2F(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t);
            const float nx = (q.x - cx) / rx;
            const float ny = (q.y - cy) / ry;
            const float u = std::hypot(nx, ny);
            if (s.filled && u <= 1.0f) {
                return true;
            }
            if (u < 1e-4f) {
                if (std::min(rx, ry) <= hitRadius) {
                    return true;
                }
                continue;
            }
            const float gx = nx / rx;
            const float gy = ny / ry;
            const float grad = std::hypot(gx, gy);
            const float approxDist = (grad > 1e-6f) ? ((u - 1.0f) * u / grad) : ((u - 1.0f) * std::min(rx, ry));
            if (s.filled ? (approxDist <= hitRadius) : (std::fabs(approxDist) <= hitRadius)) {
                return true;
            }
        }
        return false;
    }

    // Freehand (Pen / Highlighter). A long stroke's box almost always overlaps
    // the eraser, so each piece is box-rejected before the exact distance test
    // (a quadratic piece lies inside the hull of its three control points).
    const D2D1_RECT_F hitBox = D2D1::RectF(std::min(a.x, b.x) - hitRadius, std::min(a.y, b.y) - hitRadius,
                                           std::max(a.x, b.x) + hitRadius, std::max(a.y, b.y) + hitRadius);
    const auto missesHitBox = [&hitBox](D2D1_POINT_2F p, D2D1_POINT_2F q, D2D1_POINT_2F r) noexcept {
        return std::max(p.x, std::max(q.x, r.x)) < hitBox.left || std::min(p.x, std::min(q.x, r.x)) > hitBox.right ||
               std::max(p.y, std::max(q.y, r.y)) < hitBox.top || std::min(p.y, std::min(q.y, r.y)) > hitBox.bottom;
    };
    if (pts.size() == 2 || !s.smoothed) {
        for (size_t i = 0; i + 1 < pts.size(); ++i) {
            if (missesHitBox(pts[i], pts[i + 1], pts[i + 1])) {
                continue;
            }
            if (SegmentToSegmentDistSq(a, b, pts[i], pts[i + 1]) <= hitRadiusSq) {
                return true;
            }
        }
        return false;
    }

    // Smoothed freehand: matches BuildSmoothedPath (leading line, quadratic segments, tail).
    const size_t n = pts.size() - 1;
    if (SegmentToSegmentDistSq(a, b, pts[0], Mid(pts[0], pts[1])) <= hitRadiusSq) {
        return true;
    }
    for (size_t k = 1; k < n; ++k) {
        const D2D1_POINT_2F q0 = Mid(pts[k - 1], pts[k]);
        const D2D1_POINT_2F q2 = Mid(pts[k], pts[k + 1]);
        if (missesHitBox(q0, pts[k], q2)) {
            continue;
        }
        D2D1_POINT_2F prev = q0;
        constexpr int kSubdivs = 4;
        for (int sIdx = 1; sIdx <= kSubdivs; ++sIdx) {
            const D2D1_POINT_2F cur = EvalQuadratic(q0, pts[k], q2, static_cast<float>(sIdx) / kSubdivs);
            if (SegmentToSegmentDistSq(a, b, prev, cur) <= hitRadiusSq) {
                return true;
            }
            prev = cur;
        }
    }
    return SegmentToSegmentDistSq(a, b, Mid(pts[n - 1], pts[n]), pts[n]) <= hitRadiusSq;
}

// ----------------------------------------------------------------------------
// Lasso hit testing
// ----------------------------------------------------------------------------

// Even-odd point-in-polygon for small polygons (arrowheads, shape outlines).
bool PointInPolygon(D2D1_POINT_2F p, PointSpan poly) noexcept
{
    if (poly.size() < 3) {
        return false;
    }
    bool inside = false;
    for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
        const D2D1_POINT_2F a = poly[i];
        const D2D1_POINT_2F b = poly[j];
        if ((a.y > p.y) != (b.y > p.y) && p.x < a.x + (p.y - a.y) * (b.x - a.x) / (b.y - a.y)) {
            inside = !inside;
        }
    }
    return inside;
}

bool PointInRect(D2D1_POINT_2F p, const D2D1_RECT_F& r) noexcept
{
    return p.x >= r.left && p.x <= r.right && p.y >= r.top && p.y <= r.bottom;
}

// The released lasso loop with its edges bucketed into horizontal bands, so a
// hit test only visits the few edges near the tested point or segment.
// Without it, releasing a long loop over a dense drawing cost
// O(stroke points x loop edges) and stalled for well over a frame.
class LassoPolygon {
public:
    LassoPolygon(PointSpan poly, const D2D1_RECT_F& box) : poly_(poly), box_(box)
    {
        const size_t edges = poly.size() >= 2 ? poly.size() : 0;
        const size_t bands = std::clamp<size_t>(edges / 4, 1, 1024);
        const float height = box.bottom - box.top;
        bandScale_ = height > 0.0f ? static_cast<float>(bands) / height : 0.0f;
        bandStart_.assign(bands + 1, 0);
        for (size_t e = 0; e < edges; ++e) {
            const auto [lo, hi] = EdgeBands(e);
            for (size_t b = lo; b <= hi; ++b) {
                ++bandStart_[b + 1];
            }
        }
        for (size_t b = 0; b < bands; ++b) {
            bandStart_[b + 1] += bandStart_[b];
        }
        bandEdges_.resize(bandStart_.back());
        std::vector<uint32_t> fill(bandStart_.begin(), bandStart_.end() - 1);
        for (size_t e = 0; e < edges; ++e) {
            const auto [lo, hi] = EdgeBands(e);
            for (size_t b = lo; b <= hi; ++b) {
                bandEdges_[fill[b]++] = static_cast<uint32_t>(e);
            }
        }
    }

    const D2D1_RECT_F& Box() const noexcept { return box_; }
    D2D1_POINT_2F First() const noexcept { return poly_.front(); }

    // Even-odd rule, matching how the lasso fill is drawn (D2D1_FILL_MODE_ALTERNATE),
    // so a self-crossing loop selects exactly the regions it visibly shades.
    bool Contains(D2D1_POINT_2F p) const noexcept
    {
        if (poly_.size() < 3 || !PointInRect(p, box_)) {
            return false;
        }
        bool inside = false;
        const size_t band = BandOf(p.y);
        for (uint32_t k = bandStart_[band]; k < bandStart_[band + 1]; ++k) {
            const D2D1_POINT_2F a = poly_[bandEdges_[k]];
            const D2D1_POINT_2F b = poly_[(bandEdges_[k] + 1) % poly_.size()];
            if ((a.y > p.y) != (b.y > p.y) && p.x < a.x + (p.y - a.y) * (b.x - a.x) / (b.y - a.y)) {
                inside = !inside;
            }
        }
        return inside;
    }

    bool Crosses(D2D1_POINT_2F a, D2D1_POINT_2F b) const noexcept
    {
        const float minX = std::min(a.x, b.x);
        const float maxX = std::max(a.x, b.x);
        const float minY = std::min(a.y, b.y);
        const float maxY = std::max(a.y, b.y);
        if (poly_.size() < 2 || maxX < box_.left || minX > box_.right || maxY < box_.top || minY > box_.bottom) {
            return false;
        }
        for (size_t band = BandOf(minY), last = BandOf(maxY); band <= last; ++band) {
            for (uint32_t k = bandStart_[band]; k < bandStart_[band + 1]; ++k) {
                const D2D1_POINT_2F c = poly_[bandEdges_[k]];
                const D2D1_POINT_2F d = poly_[(bandEdges_[k] + 1) % poly_.size()];
                if (std::max(c.x, d.x) < minX || std::min(c.x, d.x) > maxX || std::max(c.y, d.y) < minY ||
                    std::min(c.y, d.y) > maxY) {
                    continue;
                }
                if (SegmentsIntersect(a, b, c, d)) {
                    return true;
                }
            }
        }
        return false;
    }

private:
    size_t BandOf(float y) const noexcept
    {
        const float band = std::floor((y - box_.top) * bandScale_);
        return static_cast<size_t>(std::clamp(band, 0.0f, static_cast<float>(bandStart_.size() - 2)));
    }

    std::pair<size_t, size_t> EdgeBands(size_t e) const noexcept
    {
        const float ya = poly_[e].y;
        const float yb = poly_[(e + 1) % poly_.size()].y;
        return { BandOf(std::min(ya, yb)), BandOf(std::max(ya, yb)) };
    }

    PointSpan poly_;
    D2D1_RECT_F box_;
    float bandScale_ = 0.0f;           // bands per pixel of box height
    std::vector<uint32_t> bandStart_;  // band b owns bandEdges_[bandStart_[b] .. bandStart_[b + 1])
    std::vector<uint32_t> bandEdges_;  // index of each edge's first vertex
};

// True when `line` (closed: last vertex joins the first) has a vertex inside
// the implicitly closed lasso polygon or crosses one of its edges.
bool PolylineTouchesPolygon(PointSpan line, bool closed, const LassoPolygon& lasso) noexcept
{
    for (const D2D1_POINT_2F& p : line) {
        if (lasso.Contains(p)) {
            return true;
        }
    }
    if (line.size() < 2) {
        return false;
    }
    const size_t segments = closed ? line.size() : line.size() - 1;
    for (size_t i = 0; i < segments; ++i) {
        if (lasso.Crosses(line[i], line[(i + 1) % line.size()])) {
            return true;
        }
    }
    return false;
}

// Freehand centerline as BuildSmoothedPath() draws it (leading line, four
// samples per quadratic piece, tail); raw strokes are their own polyline.
void FlattenFreehand(PointSpan pts, bool smoothed, std::vector<D2D1_POINT_2F>& out)
{
    out.clear();
    if (pts.size() <= 2 || !smoothed) {
        out.assign(pts.begin(), pts.end());
        return;
    }
    const size_t n = pts.size() - 1;
    out.reserve(n * 4 + 2);
    out.push_back(pts[0]);
    out.push_back(Mid(pts[0], pts[1]));
    for (size_t k = 1; k < n; ++k) {
        const D2D1_POINT_2F q0 = Mid(pts[k - 1], pts[k]);
        const D2D1_POINT_2F q2 = Mid(pts[k], pts[k + 1]);
        for (int step = 1; step <= 4; ++step) {
            out.push_back(EvalQuadratic(q0, pts[k], q2, static_cast<float>(step) * 0.25f));
        }
    }
    out.push_back(pts[n]);
}

// Closed outline of a Rectangle (with its rounded corners) or an Ellipse.
void FlattenBoxShape(const Stroke& s, std::vector<D2D1_POINT_2F>& out)
{
    out.clear();
    const D2D1_RECT_F r = NormalizedRect(s.points.front(), s.points.back());
    const auto arc = [&out](D2D1_POINT_2F c, float rx, float ry, float fromDeg, int steps, float sweepDeg) {
        for (int i = 0; i <= steps; ++i) {
            const float a = (fromDeg + sweepDeg * static_cast<float>(i) / static_cast<float>(steps)) *
                            (std::numbers::pi_v<float> / 180.0f);
            out.push_back(D2D1::Point2F(c.x + rx * std::cos(a), c.y + ry * std::sin(a)));
        }
    };
    if (s.tool == ToolType::Ellipse) {
        arc(D2D1::Point2F((r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f), (r.right - r.left) * 0.5f,
            (r.bottom - r.top) * 0.5f, 0.0f, 47, 360.0f * 47.0f / 48.0f);
        return;
    }
    const float radius = (s.cornerRadius > kMinCornerRadius)
                             ? std::min(s.cornerRadius, std::min(r.right - r.left, r.bottom - r.top) * 0.5f)
                             : 0.0f;
    if (radius <= 0.0f) {
        out = { D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.right, r.top), D2D1::Point2F(r.right, r.bottom),
                D2D1::Point2F(r.left, r.bottom) };
        return;
    }
    arc(D2D1::Point2F(r.right - radius, r.top + radius), radius, radius, -90.0f, 4, 90.0f);
    arc(D2D1::Point2F(r.right - radius, r.bottom - radius), radius, radius, 0.0f, 4, 90.0f);
    arc(D2D1::Point2F(r.left + radius, r.bottom - radius), radius, radius, 90.0f, 4, 90.0f);
    arc(D2D1::Point2F(r.left + radius, r.top + radius), radius, radius, 180.0f, 4, 90.0f);
}

// A stroke is lassoed when any part of its rendered geometry lies inside the
// loop or crosses it. Filled areas (shape fills, arrowheads) also count when
// the loop lies entirely inside them.
bool StrokeTouchesPolygon(const Stroke& s, float dpiScale, const LassoPolygon& lasso,
                          std::vector<D2D1_POINT_2F>& scratch)
{
    if (s.tool == ToolType::Eraser || s.points.empty()) {
        return false;
    }
    if (!RectsIntersect(CachedBounds(s, dpiScale), Inflate(lasso.Box(), 1.0f))) {
        return false;
    }
    const auto& pts = s.points;
    switch (s.tool) {
    case ToolType::Pen:
    case ToolType::Highlighter:
        FlattenFreehand(pts, s.smoothed, scratch);
        return PolylineTouchesPolygon(scratch, false, lasso);
    case ToolType::Line: {
        const std::array<D2D1_POINT_2F, 2> line{ pts.front(), pts.back() };
        return PolylineTouchesPolygon(line, false, lasso);
    }
    case ToolType::Arrow: {
        const std::array<D2D1_POINT_2F, 2> shaft{ pts.front(), pts.back() };
        if (PolylineTouchesPolygon(shaft, false, lasso)) {
            return true;
        }
        const float dx = shaft[1].x - shaft[0].x;
        const float dy = shaft[1].y - shaft[0].y;
        const float len = std::hypot(dx, dy);
        if (len < kDegenerateLength) {
            return false;
        }
        const float headLen = ClampedArrowHeadLength(s.width, dpiScale, len, s.doubleArrow);
        const auto headTouches = [&](D2D1_POINT_2F tip, float ux, float uy) {
            const std::array<D2D1_POINT_2F, 3> head = ArrowHeadTriangle(tip, ux, uy, headLen);
            return PolylineTouchesPolygon(head, true, lasso) || PointInPolygon(lasso.First(), head);
        };
        return headTouches(shaft[1], dx / len, dy / len) ||
               (s.doubleArrow && headTouches(shaft[0], -dx / len, -dy / len));
    }
    case ToolType::Rectangle:
    case ToolType::Ellipse:
        FlattenBoxShape(s, scratch);
        return PolylineTouchesPolygon(scratch, true, lasso) ||
               (s.filled && PointInPolygon(lasso.First(), scratch));
    case ToolType::Eraser:
    case ToolType::Lasso:
    default:
        return false;
    }
}

D2D1_RECT_F OffsetRect(const D2D1_RECT_F& r, float dx, float dy) noexcept
{
    return D2D1::RectF(r.left + dx, r.top + dy, r.right + dx, r.bottom + dy);
}

D2D1_POINT_2F ScalePoint(D2D1_POINT_2F p, D2D1_POINT_2F anchor, float sx, float sy) noexcept
{
    return D2D1::Point2F(anchor.x + (p.x - anchor.x) * sx, anchor.y + (p.y - anchor.y) * sy);
}

D2D1_RECT_F ScaleRect(const D2D1_RECT_F& r, D2D1_POINT_2F anchor, float sx, float sy) noexcept
{
    const D2D1_POINT_2F a = ScalePoint(D2D1::Point2F(r.left, r.top), anchor, sx, sy);
    const D2D1_POINT_2F b = ScalePoint(D2D1::Point2F(r.right, r.bottom), anchor, sx, sy);
    return D2D1::RectF(std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y));
}

void ScaleStrokePoints(PointSpan src, D2D1_POINT_2F anchor, float sx, float sy, std::vector<D2D1_POINT_2F>& dst)
{
    dst.resize(src.size());
    for (size_t i = 0; i < src.size(); ++i) {
        dst[i] = ScalePoint(src[i], anchor, sx, sy);
    }
}

float ClampSignedExtent(float desired, float minExtent) noexcept
{
    return (desired < 0.0f) ? std::min(desired, -minExtent) : std::max(desired, minExtent);
}

void TranslateStroke(Stroke& s, float dx, float dy, float dpiScale) noexcept
{
    for (D2D1_POINT_2F& p : s.points) {
        p.x += dx;
        p.y += dy;
    }
    s.bounds = ComputeStrokeBounds(s, dpiScale);
}

// Exact tight bounds of a stroke plus its `extraRadius` outline (no dirty-rect
// padding), so the dashed selection box hugs the rendered aura outline directly.
D2D1_RECT_F TightStrokeBounds(const Stroke& s, PointSpan pts, float dpiScale, float extraRadius)
{
    if (pts.empty()) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    bool any = false;
    D2D1_RECT_F r{};
    const auto includeDisc = [&](D2D1_POINT_2F pt, float rad) noexcept {
        const D2D1_RECT_F d = D2D1::RectF(pt.x - rad, pt.y - rad, pt.x + rad, pt.y + rad);
        r = any ? UnionRect(r, d) : d;
        any = true;
    };

    switch (s.tool) {
    case ToolType::Pen:
    case ToolType::Highlighter:
    case ToolType::Eraser: {
        const bool hasPressure = !s.pressures.empty() && s.pressures.size() == pts.size();
        if (pts.size() == 1) {
            const float w = hasPressure ? PressureWidth(s.width, s.pressures[0]) : s.width;
            includeDisc(pts[0], w * 0.5f + extraRadius);
            return r;
        }
        if (hasPressure) {
            thread_local std::vector<PressureSample> samples;
            const bool straight = pts.size() == 2;
            BuildPressureSamples(s.width, straight ? false : s.smoothed, pts, s.pressures, 0, pts.size() - 1, true,
                                 samples);
            for (const PressureSample& sample : samples) {
                includeDisc(sample.pt, sample.r + extraRadius);
            }
            return r;
        }
        const float rad = s.width * 0.5f + extraRadius;
        if (!s.smoothed || pts.size() <= 2) {
            for (const D2D1_POINT_2F& p : pts) {
                includeDisc(p, rad);
            }
            return r;
        }
        // Smoothed freehand: leading line P[0]->Mid(0,1), quadratic pieces
        // Mid(k-1,k) -- P[k] -- Mid(k,k+1), trailing line Mid(n-1,n)->P[n].
        includeDisc(pts.front(), rad);
        includeDisc(pts.back(), rad);
        const size_t n = pts.size() - 1;
        for (size_t k = 1; k < n; ++k) {
            const D2D1_POINT_2F q0 = Mid(pts[k - 1], pts[k]);
            const D2D1_POINT_2F q2 = Mid(pts[k], pts[k + 1]);
            includeDisc(q0, rad);
            includeDisc(q2, rad);
            const float dxDenom = q0.x - 2.0f * pts[k].x + q2.x;
            if (std::fabs(dxDenom) > 1e-6f) {
                const float tx = (q0.x - pts[k].x) / dxDenom;
                if (tx > 0.0f && tx < 1.0f) {
                    includeDisc(EvalQuadratic(q0, pts[k], q2, tx), rad);
                }
            }
            const float dyDenom = q0.y - 2.0f * pts[k].y + q2.y;
            if (std::fabs(dyDenom) > 1e-6f) {
                const float ty = (q0.y - pts[k].y) / dyDenom;
                if (ty > 0.0f && ty < 1.0f) {
                    includeDisc(EvalQuadratic(q0, pts[k], q2, ty), rad);
                }
            }
        }
        return r;
    }
    case ToolType::Line: {
        const float rad = s.width * 0.5f + extraRadius;
        includeDisc(pts.front(), rad);
        includeDisc(pts.back(), rad);
        return r;
    }
    case ToolType::Arrow: {
        const D2D1_POINT_2F start = pts.front();
        const D2D1_POINT_2F tip = pts.back();
        const float dx = tip.x - start.x;
        const float dy = tip.y - start.y;
        const float len = std::hypot(dx, dy);
        const float shaftRad = s.width * 0.5f + extraRadius;
        if (len < kDegenerateLength) {
            includeDisc(tip, shaftRad);
            return r;
        }
        const float ux = dx / len;
        const float uy = dy / len;
        const float headLen = ClampedArrowHeadLength(s.width, dpiScale, len, s.doubleArrow);
        const float inset = headLen * kArrowShaftInsetRatio;
        const float shaftFrom = s.doubleArrow ? inset : 0.0f;
        const float shaftTo = len - inset;
        if (shaftTo - shaftFrom > kDegenerateLength) {
            includeDisc(D2D1::Point2F(start.x + ux * shaftFrom, start.y + uy * shaftFrom), shaftRad);
            includeDisc(D2D1::Point2F(start.x + ux * shaftTo, start.y + uy * shaftTo), shaftRad);
        }
        const float headRad = std::max(1.0f, s.width * 0.35f) * 0.5f + extraRadius;
        const auto addHead = [&](D2D1_POINT_2F hTip, float hx, float hy) {
            for (const D2D1_POINT_2F& v : ArrowHeadTriangle(hTip, hx, hy, headLen)) {
                includeDisc(v, headRad);
            }
        };
        addHead(tip, ux, uy);
        if (s.doubleArrow) {
            addHead(start, -ux, -uy);
        }
        return r;
    }
    case ToolType::Rectangle:
    case ToolType::Ellipse: {
        const D2D1_RECT_F box = NormalizedRect(pts.front(), pts.back());
        return Inflate(box, s.width * 0.5f + extraRadius);
    }
    default:
        return Inflate(StrokeBounds(s.tool, EffectiveMaxWidth(s.width, !s.pressures.empty()), dpiScale, pts),
                       extraRadius);
    }
}

D2D1_RECT_F TightStrokeBounds(const Stroke& s, float dpiScale, float extraRadius)
{
    return TightStrokeBounds(s, s.points, dpiScale, extraRadius);
}

// Eraser strokes replace ink with transparent pixels: PRIMITIVE_BLEND_COPY with
// per-primitive AA yields dst * (1 - coverage), i.e. DESTINATION_OUT with
// smooth edges. Everything else uses normal SOURCE_OVER.
template <typename DrawFn>
void WithToolBlend(ToolType tool, ID2D1DeviceContext* inkCtx, DrawFn&& draw)
{
    if (tool != ToolType::Eraser) {
        draw();
        return;
    }
    if (inkCtx == nullptr) {
        DebugLog(L"StrokeEngine: eraser skipped (ink target lacks ID2D1DeviceContext)");
        return;
    }
    inkCtx->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
    draw();
    inkCtx->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
}

// Runs `draw(inkCtx, brush)` inside BeginDraw/EndDraw on the ink layer with
// identity transform and 1:1 physical-pixel units.
template <typename DrawFn>
bool RunInkSession(ID2D1BitmapRenderTarget* inkTarget, DrawFn&& draw)
{
    ComPtr<ID2D1DeviceContext> inkCtx;
    if (FAILED(inkTarget->QueryInterface(IID_PPV_ARGS(&inkCtx)))) {
        inkCtx.Reset();
    }

    inkTarget->SetTransform(D2D1::Matrix3x2F::Identity());
    inkTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (inkCtx) {
        inkCtx->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
        inkCtx->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    }

    ComPtr<ID2D1SolidColorBrush> brush;
    HRESULT hr = inkTarget->CreateSolidColorBrush(kTransparent, &brush);
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: CreateSolidColorBrush (ink)", hr);
        return false;
    }

    inkTarget->BeginDraw();
    draw(inkCtx.Get(), brush.Get());
    if (inkCtx) {
        inkCtx->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    }
    hr = inkTarget->EndDraw();
    if (FAILED(hr)) {
        DebugLogHr(IsDeviceLostHr(hr) ? L"StrokeEngine: ink EndDraw (device lost)" : L"StrokeEngine: ink EndDraw",
                   hr);
        return false;
    }
    return true;
}

} // namespace

// ============================================================================
// Session / configuration
// ============================================================================

void StrokeEngine::ResetSession(UINT canvasWidth, UINT canvasHeight, float dpiScale)
{
    canvasWidth_ = canvasWidth;
    canvasHeight_ = canvasHeight;
    dpiScale_ = SanitizeScale(dpiScale);

    drawing_ = false;
    wholeStrokeErasing_ = false;
    activeRemovedStrokes_.clear();
    activeStroke_ = Stroke{};
    startPoint_ = currentPoint_ = D2D1::Point2F(0.0f, 0.0f);
    shiftHeld_ = false;
    altHeld_ = false;
    flushedSegments_ = 0;
    tentativeValid_ = false;

    completedStrokes_.clear();
    undoStack_.clear();
    redoStack_.clear();
    pendingCommits_.clear();
    needsReplay_ = false;
    hasReplayRegion_ = false;
    inkTargetSynced_ = false;

    selectedIndices_.clear();
    selectionDrag_ = SelectionDrag::None;
    scaleHandle_ = SelectionHandle::None;
    scaleStartGeomBounds_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    scaleAnchor_ = D2D1::Point2F(0.0f, 0.0f);
    scaleSx_ = 1.0f;
    scaleSy_ = 1.0f;
    scaledVisualBounds_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    scaledStrokeBounds_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    scaleEdgePadL_ = scaleEdgePadR_ = scaleEdgePadT_ = scaleEdgePadB_ = 0.0f;
    scaleMaxStrokePad_ = 0.0f;
    scaleBitmapSourceRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    scaleUseBitmapPreview_ = false;
    selectionHidden_ = false;
    boxOverlayValid_ = false;
    groupOverlayShown_ = false;
    scaleOverlayShown_ = false;
    overlayScaleHandle_ = SelectionHandle::None;
    overlayScaleSx_ = 1.0f;
    overlayScaleSy_ = 1.0f;
    lassoOverlayValid_ = false;
    lassoPoints_.clear();
    lassoRun_.clear();
    ReleaseDragGroupCache();
    ReleaseSelectionAuraCache();
    ReleasePreSelectAuraCache();
    clipboardStrokes_.clear();
    pasteSerial_ = 0;

    pendingDirtyRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    hasPendingDirty_ = false;
    pendingFullRedraw_ = false;
    previewValid_ = false;

    cursorVisible_ = false;
    hoverAltHeld_ = false;
    ringValid_ = false;
    snapIndicatorKind_ = SnapKind::None;
    snapIndicatorVisible_ = false;
    snapIndicatorValid_ = false;

    virtualCursorVisible_ = false;
    virtualCursorValid_ = false;

    SyncHistoryFlags();
}

void StrokeEngine::PauseSession()
{
    // Drop any unfinished drag (restoring uncommitted whole-stroke removals),
    // clear transient bounds/cursor state, and keep completedStrokes_ +
    // undoStack_ + redoStack_ intact in CPU RAM with zero GPU references.
    // The stroke clipboard survives, so copy / paste works across freezes.
    DiscardActiveStroke();
    selectedIndices_.clear();
    scaleHandle_ = SelectionHandle::None;
    scaleStartGeomBounds_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    scaleAnchor_ = D2D1::Point2F(0.0f, 0.0f);
    scaleSx_ = 1.0f;
    scaleSy_ = 1.0f;
    scaledVisualBounds_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    scaledStrokeBounds_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    scaleEdgePadL_ = scaleEdgePadR_ = scaleEdgePadT_ = scaleEdgePadB_ = 0.0f;
    scaleMaxStrokePad_ = 0.0f;
    scaleBitmapSourceRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    scaleUseBitmapPreview_ = false;
    boxOverlayValid_ = false;
    groupOverlayShown_ = false;
    scaleOverlayShown_ = false;
    overlayScaleHandle_ = SelectionHandle::None;
    overlayScaleSx_ = 1.0f;
    overlayScaleSy_ = 1.0f;
    lassoOverlayValid_ = false;
    ReleaseDragGroupCache();
    ReleaseSelectionAuraCache();
    ReleasePreSelectAuraCache();
    canvasWidth_ = 0;
    canvasHeight_ = 0;

    pendingCommits_.clear();
    needsReplay_ = !completedStrokes_.empty();
    hasReplayRegion_ = false;
    inkTargetSynced_ = false;

    pendingDirtyRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    hasPendingDirty_ = false;
    pendingFullRedraw_ = false;
    previewValid_ = false;

    cursorVisible_ = false;
    hoverAltHeld_ = false;
    ringValid_ = false;
    snapIndicatorKind_ = SnapKind::None;
    snapIndicatorVisible_ = false;
    snapIndicatorValid_ = false;

    virtualCursorVisible_ = false;
    virtualCursorValid_ = false;

    SyncHistoryFlags();
}

void StrokeEngine::ResumeSession(UINT canvasWidth,
                                 UINT canvasHeight,
                                 float dpiScale,
                                 ID2D1Factory1* factory,
                                 ID2D1BitmapRenderTarget* inkTarget)
{
    canvasWidth_ = canvasWidth;
    canvasHeight_ = canvasHeight;
    dpiScale_ = SanitizeScale(dpiScale);

    drawing_ = false;
    wholeStrokeErasing_ = false;
    activeRemovedStrokes_.clear();
    activeStroke_ = Stroke{};
    startPoint_ = currentPoint_ = D2D1::Point2F(0.0f, 0.0f);
    shiftHeld_ = false;
    altHeld_ = false;
    flushedSegments_ = 0;
    tentativeValid_ = false;

    selectedIndices_.clear();
    selectionDrag_ = SelectionDrag::None;
    scaleHandle_ = SelectionHandle::None;
    scaleStartGeomBounds_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    scaleAnchor_ = D2D1::Point2F(0.0f, 0.0f);
    scaleSx_ = 1.0f;
    scaleSy_ = 1.0f;
    scaledVisualBounds_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    scaledStrokeBounds_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    scaleEdgePadL_ = scaleEdgePadR_ = scaleEdgePadT_ = scaleEdgePadB_ = 0.0f;
    scaleMaxStrokePad_ = 0.0f;
    scaleBitmapSourceRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    scaleUseBitmapPreview_ = false;
    selectionHidden_ = false;
    boxOverlayValid_ = false;
    groupOverlayShown_ = false;
    scaleOverlayShown_ = false;
    overlayScaleHandle_ = SelectionHandle::None;
    overlayScaleSx_ = 1.0f;
    overlayScaleSy_ = 1.0f;
    lassoOverlayValid_ = false;
    lassoPoints_.clear();
    lassoRun_.clear();
    ReleaseDragGroupCache();
    ReleaseSelectionAuraCache();
    ReleasePreSelectAuraCache();

    pendingCommits_.clear();
    pendingDirtyRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    hasPendingDirty_ = false;
    pendingFullRedraw_ = false;
    previewValid_ = false;

    cursorVisible_ = false;
    hoverAltHeld_ = false;
    ringValid_ = false;
    snapIndicatorKind_ = SnapKind::None;
    snapIndicatorVisible_ = false;
    snapIndicatorValid_ = false;

    virtualCursorVisible_ = false;
    virtualCursorValid_ = false;

    SyncHistoryFlags();

    // Arrowhead size depends on the DPI scale: re-derive every cached bound
    // (including strokes parked in the undo / redo history) for this monitor.
    const auto refresh = [this](Stroke& stroke) { stroke.bounds = ComputeStrokeBounds(stroke, dpiScale_); };
    for (Stroke& stroke : completedStrokes_) {
        refresh(stroke);
    }
    for (std::vector<HistoryAction>* stack : { &undoStack_, &redoStack_ }) {
        for (HistoryAction& action : *stack) {
            refresh(action.stroke);
            for (Stroke& stroke : action.strokes) {
                refresh(stroke);
            }
            for (RemovedStroke& removed : action.removed) {
                refresh(removed.stroke);
            }
        }
    }
    for (Stroke& stroke : clipboardStrokes_) {
        refresh(stroke);
    }

    hasReplayRegion_ = false;
    needsReplay_ = !completedStrokes_.empty();
    inkTargetSynced_ = false;
    if (needsReplay_ && inkTarget != nullptr) {
        // Populate inkTarget before FreezeCanvas::PresentFull() so frame 1
        // already shows the remembered drawing with zero extra presents.
        ReplayAll(factory, inkTarget);
    }
    inkTargetSynced_ = (inkTarget != nullptr) && !needsReplay_ && !hasReplayRegion_ && pendingCommits_.empty() &&
                       !HasUnflushedSegments() && !selectionHidden_ && !drawing_;
}

void StrokeEngine::ClearDeviceResources()
{
    strokeStyle_.Reset();
    styleFactory_.Reset();
    dashedStrokeStyle_.Reset();
    dashFactory_.Reset();
    selectionDashStyle_.Reset();
    selectionDashFactory_.Reset();
    selectionBoxDashStyle_.Reset();
    selectionBoxHaloDashStyle_.Reset();
    selectionBoxDashFactory_.Reset();
    ReleaseDragGroupCache();      // rebuilt on the next flush, on whatever device is current then
    ReleaseSelectionAuraCache();
    ReleasePreSelectAuraCache();
    inkTargetSynced_ = false;
    if (ShowsLassoLoop()) {
        lassoPreSelectDirty_ = true;
    }
    // A recreated ink target starts blank: rebuild it from the vector history.
    if (!completedStrokes_.empty() || flushedSegments_ > 0) {
        needsReplay_ = true;
    }
}

const ToolState& StrokeEngine::GetState() const noexcept
{
    return state_;
}

void StrokeEngine::SetTool(ToolType tool)
{
    if (tool == state_.tool) {
        return;
    }
    if (selectionDrag_ != SelectionDrag::None) {
        EndSelectionDrag(dragCurrent_, dragShift_); // keep the user's move / clone
    } else if (drawing_) {
        EndStroke(currentPoint_, shiftHeld_); // keep the user's work
    }
    if (!selectedIndices_.empty()) {
        SetSelection({}); // a selection only exists under the Lasso tool
    }
    state_.tool = tool;
    RefreshEraserRing();    // removes the ghost ring when leaving the eraser
    RefreshSnapIndicator();
    RefreshVirtualCursor(); // crosshair <-> eraser dot have different bounds
}

void StrokeEngine::SetColorIndex(int colorIndex)
{
    state_.colorIndex = std::clamp(colorIndex, 0, static_cast<int>(kColorPaletteCount) - 1);
}

void StrokeEngine::SetBrushSize(BrushSize size)
{
    if (size == state_.size) {
        return;
    }
    state_.size = size;
    RefreshEraserRing(); // ring radius follows the eraser size
}

void StrokeEngine::SetConfig(const AppConfig& config)
{
    AppConfig next = config;
    next.Sanitize();

    const float oldEraserWidth = GetStrokeWidthPx(ToolType::Eraser, state_.size, dpiScale_, config_);
    const bool oldWholeStroke = config_.eraserWholeStroke;
    config_ = next;
    const float newEraserWidth = GetStrokeWidthPx(ToolType::Eraser, state_.size, dpiScale_, config_);

    // The active stroke keeps the style latched at BeginStroke(); only the
    // eraser ring is live UI and must follow a resized or mode-switched eraser
    // immediately (dirtying both old and new ring bounds so no ghost remains).
    if (state_.tool == ToolType::Eraser) {
        if (oldEraserWidth != newEraserWidth) {
            RefreshEraserRing();
        } else if (oldWholeStroke != config_.eraserWholeStroke && ringValid_) {
            AddDirty(ringBounds_);
        }
    }
    RefreshSnapIndicator();
}

const AppConfig& StrokeEngine::GetConfig() const noexcept
{
    return config_;
}

// ============================================================================
// Pointer ingestion (records only; never renders)
// ============================================================================

void StrokeEngine::BeginStroke(D2D1_POINT_2F pt, bool shiftHeld, float pressure, bool altHeld,
                               bool isStylus)
{
    if (!IsFinitePoint(pt)) {
        return; // a NaN / inf sample would poison bounds, dirty rects and hit tests
    }
    // Missed button-up: commit whatever drag was in progress.
    if (selectionDrag_ != SelectionDrag::None) {
        EndSelectionDrag(dragCurrent_, dragShift_);
    } else if (drawing_) {
        EndStroke(currentPoint_, shiftHeld_, activeHasPressure_ ? lastPressure_ : -1.0f);
    }
    TrackCursorDuringStroke(pt);

    const ToolType tool = state_.tool;
    if (tool == ToolType::Lasso) {
        BeginSelectionDrag(pt, shiftHeld, altHeld);
        return;
    }
    if (tool == ToolType::Eraser && config_.eraserWholeStroke) {
        // Full-trace eraser: swipe across any visible ink stroke to remove the
        // whole trace cleanly (undoable / redoable as one history entry).
        activeStroke_ = Stroke{};
        activeRemovedStrokes_.clear();
        activeHasPressure_ = false;
        startPoint_ = pt;
        currentPoint_ = pt;
        shiftHeld_ = false;
        flushedSegments_ = 0;
        drawing_ = true;
        wholeStrokeErasing_ = true;
        previewValid_ = false;
        EraseTouchedStrokes(pt, pt);
        return;
    }

    const bool smoothing = IsSmoothingActive(config_, isStylus);
    const bool usePressure = IsFreehandTool(tool) && config_.penPressureEnabled && pressure >= 0.0f;

    // Latch the full style onto the stroke: undo / replay never consult config_.
    activeStroke_ = Stroke{};
    activeStroke_.tool = tool;
    activeStroke_.color = GetColorForTool(tool, state_.colorIndex, config_);
    activeStroke_.width = GetStrokeWidthPx(tool, state_.size, dpiScale_, config_);
    activeStroke_.smoothed = smoothing;
    if (tool == ToolType::Rectangle) {
        activeStroke_.cornerRadius = config_.rectCornerRadiusDip * dpiScale_;
    }
    if (IsBoxShapeTool(tool)) {
        activeStroke_.filled = config_.shapeFilled;
        activeStroke_.fillAlpha = config_.shapeFillAlpha;
    }
    if (IsShapeTool(tool)) {
        activeStroke_.dashed = config_.shapeDashed;
    }
    if (tool == ToolType::Arrow) {
        activeStroke_.doubleArrow = config_.arrowDoubleHeaded;
    }
    if (IsFreehandTool(tool)) {
        activeStroke_.points.reserve(512);
        if (usePressure) {
            activeStroke_.pressures.reserve(512);
        }
    }
    D2D1_POINT_2F effectiveStart = pt;
    if (IsShapeTool(tool) && !altHeld) {
        FindSnapTarget(pt, effectiveStart, nullptr);
    }
    activeStroke_.points.push_back(effectiveStart); // start point (exact or snapped to shape anchor)
    activeHasPressure_ = usePressure;
    if (usePressure) {
        lastPressure_ = std::clamp(pressure, 0.0f, 1.0f);
        activeStroke_.pressures.push_back(lastPressure_);
    }

    // Freehand capture filter for this stroke. The eraser never lags: it must
    // stay exactly under its cursor ring, so it gets no EMA stabilizer and raw
    // 1-px spacing.
    if (smoothing && tool != ToolType::Eraser) {
        const float t = isStylus ? config_.stylusSmoothingStrength : config_.smoothingStrength;
        minPointSpacing_ = (kSmoothSpacingMinDip + (kSmoothSpacingMaxDip - kSmoothSpacingMinDip) * t) * dpiScale_;
        emaAlpha_ = (t > kEmaMinStrength) ? 1.0f - kEmaStrengthWeight * t : 1.0f;
    } else {
        minPointSpacing_ = kRawPointSpacing;
        emaAlpha_ = 1.0f;
    }

    startPoint_ = effectiveStart;
    currentPoint_ = pt;
    shiftHeld_ = shiftHeld;
    altHeld_ = altHeld;
    flushedSegments_ = 0;
    tentativeValid_ = false;
    drawing_ = true;

    previewValid_ = false;
    RefreshPreview(false);
    RefreshSnapIndicator();
}

void StrokeEngine::AddStrokePoint(D2D1_POINT_2F pt, bool shiftHeld, float pressure, bool altHeld)
{
    if (!IsFinitePoint(pt)) {
        return;
    }
    if (selectionDrag_ != SelectionDrag::None) {
        UpdateSelectionDrag(pt, shiftHeld);
        return;
    }
    if (!drawing_) {
        return;
    }
    TrackCursorDuringStroke(pt);

    if (wholeStrokeErasing_) {
        const D2D1_POINT_2F prev = currentPoint_;
        currentPoint_ = pt;
        EraseTouchedStrokes(prev, pt);
        return;
    }

    const bool modeChanged = ApplyShiftState(shiftHeld);
    const bool altChanged = altHeld_ != altHeld;
    altHeld_ = altHeld;
    const bool moved = pt.x != currentPoint_.x || pt.y != currentPoint_.y;
    currentPoint_ = pt;

    const ToolType tool = activeStroke_.tool;
    const bool prevTentativeValid = tentativeValid_;
    const D2D1_POINT_2F prevTentativePoint = tentativePoint_;
    const float prevTentativePressure = tentativePressure_;
    const bool appended = IsFreehandTool(tool) && AppendFilteredPoint(pt, pressure);
    const bool tentativeChanged =
        !appended &&
        (tentativeValid_ != prevTentativeValid ||
         (tentativeValid_ && (tentativePoint_.x != prevTentativePoint.x ||
                              tentativePoint_.y != prevTentativePoint.y ||
                              (activeHasPressure_ && tentativePressure_ != prevTentativePressure))));

    if (modeChanged || (altChanged && IsShapeTool(tool))) {
        RefreshPreview(false);
    } else if (IsStraightLineMode() || IsShapeTool(tool)) {
        if (moved) {
            RefreshPreview(false);
        }
    } else if (appended) {
        // Highlighter: only the last few points changed. Pen: tail moved.
        RefreshPreview(tool == ToolType::Highlighter, prevTentativeValid ? &prevTentativePoint : nullptr);
    } else if (tentativeChanged) {
        if (tool == ToolType::Highlighter) {
            RefreshHighlighterTentative(prevTentativeValid, prevTentativePoint);
        } else if (tool == ToolType::Pen) {
            RefreshPreview(false);
        }
    }
    if (IsShapeTool(tool)) {
        RefreshSnapIndicator();
    }
}

void StrokeEngine::EndStroke(D2D1_POINT_2F pt, bool shiftHeld, float pressure, bool altHeld)
{
    if (selectionDrag_ != SelectionDrag::None) {
        EndSelectionDrag(IsFinitePoint(pt) ? pt : dragCurrent_, shiftHeld);
        return;
    }
    if (!drawing_) {
        return;
    }
    if (!IsFinitePoint(pt)) {
        pt = currentPoint_; // still commit the stroke, ending at the last good sample
    }
    TrackCursorDuringStroke(pt);

    if (wholeStrokeErasing_) {
        const D2D1_POINT_2F prev = currentPoint_;
        currentPoint_ = pt;
        EraseTouchedStrokes(prev, pt);
        drawing_ = false;
        wholeStrokeErasing_ = false;
        if (!activeRemovedStrokes_.empty()) {
            HistoryAction action;
            action.kind = HistoryAction::Kind::EraseStrokes;
            action.removed = std::move(activeRemovedStrokes_);
            undoStack_.push_back(std::move(action));
            redoStack_.clear();
            SyncHistoryFlags();
        }
        activeRemovedStrokes_.clear();
        return;
    }

    ApplyShiftState(shiftHeld);
    altHeld_ = altHeld;
    currentPoint_ = pt;

    const ToolType tool = activeStroke_.tool;
    if (IsFreehandTool(tool)) {
        // Bypass the stabilizer: the stroke ends exactly at the release point.
        AppendFinalPoint(pt, pressure);
    }

    std::vector<D2D1_POINT_2F> points;
    std::vector<float> pressures;
    size_t drawnSegments = 0;

    if (IsStraightLineMode()) {
        points = { startPoint_, currentPoint_ };
    } else if (IsShapeTool(tool)) {
        points = { startPoint_, ResolveActiveShapeEnd() };
    } else {
        if (IsIncrementalInkStroke()) {
            drawnSegments = flushedSegments_;
        }
        points = std::move(activeStroke_.points);
        points.shrink_to_fit();
        if (activeHasPressure_ && activeStroke_.pressures.size() == points.size()) {
            pressures = std::move(activeStroke_.pressures);
            pressures.shrink_to_fit();
        }
    }

    // Inherit every latched style field (color, width, smoothed, fill, dash,
    // corner radius, double arrow) from the active stroke.
    Stroke committed = std::move(activeStroke_);
    committed.points = std::move(points);
    committed.pressures = std::move(pressures);
    committed.bounds = ComputeStrokeBounds(committed, dpiScale_);

    // The live preview disappears this frame; the commit's own bounds are
    // added when FlushToInkTarget() actually draws it.
    if (previewValid_) {
        AddDirty(previewBounds_);
    }
    previewValid_ = false;

    drawing_ = false;
    activeHasPressure_ = false;
    activeStroke_ = Stroke{};
    shiftHeld_ = false;
    altHeld_ = false;
    flushedSegments_ = 0;
    tentativeValid_ = false;

    completedStrokes_.push_back(std::move(committed));
    HistoryAction action;
    action.kind = HistoryAction::Kind::AddStroke;
    undoStack_.push_back(std::move(action));
    redoStack_.clear(); // new stroke starts a fresh branch of history
    pendingCommits_.push_back(PendingCommit{ completedStrokes_.size() - 1, drawnSegments });
    SyncHistoryFlags();
    RefreshSnapIndicator();
}

void StrokeEngine::CancelActiveStroke()
{
    DiscardActiveStroke();
}

void StrokeEngine::UpdateCursor(D2D1_POINT_2F pt, bool insideCanvas, bool altHeld)
{
    if (!IsFinitePoint(pt)) {
        return;
    }
    cursorPos_ = pt;
    cursorVisible_ = insideCanvas;
    hoverAltHeld_ = altHeld;
    RefreshEraserRing();
    RefreshSnapIndicator();
}

void StrokeEngine::SetHardwareEraserRing(bool enabled)
{
    if (hardwareEraserRing_ == enabled) {
        return;
    }
    hardwareEraserRing_ = enabled;
    RefreshEraserRing();
}

void StrokeEngine::SetVirtualCursor(D2D1_POINT_2F pt, bool visible)
{
    if (!IsFinitePoint(pt)) {
        pt = virtualCursorPos_;
    }
    virtualCursorPos_ = pt;
    virtualCursorVisible_ = visible;
    RefreshVirtualCursor();
}

// ============================================================================
// Vector undo / clear
// ============================================================================

bool StrokeEngine::Undo(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget)
{
    if (IsDrawing()) {
        // Undo mid-drag drops only the stroke in progress.
        DiscardActiveStroke();
        if (inkTarget != nullptr) {
            if (needsReplay_) {
                ReplayAll(factory, inkTarget);
            } else if (hasReplayRegion_) {
                ReplayRegion(factory, inkTarget);
            }
            inkTargetSynced_ = !needsReplay_ && !hasReplayRegion_ && pendingCommits_.empty() &&
                               !HasUnflushedSegments() && !selectionHidden_ && !drawing_;
        }
        return true;
    }
    if (undoStack_.empty()) {
        return false;
    }

    SetSelection({}); // indices are about to shift
    HistoryAction action = std::move(undoStack_.back());
    undoStack_.pop_back();
    switch (action.kind) {
    case HistoryAction::Kind::AddStroke:
        if (!completedStrokes_.empty()) {
            action.stroke = std::move(completedStrokes_.back());
            completedStrokes_.pop_back();
            RequestRegionReplay(CachedBounds(action.stroke, dpiScale_));
        }
        break;
    case HistoryAction::Kind::AddStrokes: {
        const size_t n = std::min(action.count, completedStrokes_.size());
        const auto first = completedStrokes_.end() - static_cast<std::ptrdiff_t>(n);
        action.strokes.assign(std::make_move_iterator(first), std::make_move_iterator(completedStrokes_.end()));
        completedStrokes_.erase(first, completedStrokes_.end());
        for (const Stroke& stroke : action.strokes) {
            RequestRegionReplay(CachedBounds(stroke, dpiScale_));
        }
        break;
    }
    case HistoryAction::Kind::EraseStrokes:
        // Re-insert erased strokes in reverse order to restore exact Z-order.
        for (auto it = action.removed.rbegin(); it != action.removed.rend(); ++it) {
            const size_t pos = std::min(it->index, completedStrokes_.size());
            completedStrokes_.insert(completedStrokes_.begin() + static_cast<std::ptrdiff_t>(pos), it->stroke);
            RequestRegionReplay(CachedBounds(it->stroke, dpiScale_));
        }
        break;
    case HistoryAction::Kind::MoveStrokes:
        TranslateStrokes(action.indices, -action.dx, -action.dy, true);
        break;
    case HistoryAction::Kind::ScaleStrokes:
        ApplyTransformedStrokes(action.transformed, false);
        break;
    }
    redoStack_.push_back(std::move(action));
    SyncHistoryFlags();
    RefreshSnapIndicator();

    if (inkTarget != nullptr) {
        // On failure the replay flags stay set and the next flush retries.
        if (needsReplay_) {
            ReplayAll(factory, inkTarget);
        } else if (hasReplayRegion_) {
            ReplayRegion(factory, inkTarget);
        }
        inkTargetSynced_ = !needsReplay_ && !hasReplayRegion_ && pendingCommits_.empty() &&
                           !HasUnflushedSegments() && !selectionHidden_ && !drawing_;
    }
    return true;
}

bool StrokeEngine::Redo(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget)
{
    if (redoStack_.empty()) {
        return false;
    }
    if (IsDrawing()) {
        DiscardActiveStroke();
    }
    SetSelection({}); // indices are about to shift

    HistoryAction action = std::move(redoStack_.back());
    redoStack_.pop_back();
    switch (action.kind) {
    case HistoryAction::Kind::AddStroke:
        // Region replay (not a plain draw on top) keeps exact layering, e.g.
        // a redone eraser stroke over translucent highlighter.
        RequestRegionReplay(CachedBounds(action.stroke, dpiScale_));
        completedStrokes_.push_back(std::move(action.stroke));
        action.stroke = Stroke{};
        break;
    case HistoryAction::Kind::AddStrokes:
        for (Stroke& stroke : action.strokes) {
            RequestRegionReplay(CachedBounds(stroke, dpiScale_));
            completedStrokes_.push_back(std::move(stroke));
        }
        action.strokes.clear();
        break;
    case HistoryAction::Kind::EraseStrokes:
        // Re-apply removals in forward order (exact inverse of Undo's reverse insert).
        for (const RemovedStroke& item : action.removed) {
            if (item.index < completedStrokes_.size()) {
                RequestRegionReplay(CachedBounds(completedStrokes_[item.index], dpiScale_));
                completedStrokes_.erase(completedStrokes_.begin() + static_cast<std::ptrdiff_t>(item.index));
            }
        }
        break;
    case HistoryAction::Kind::MoveStrokes:
        TranslateStrokes(action.indices, action.dx, action.dy, true);
        break;
    case HistoryAction::Kind::ScaleStrokes:
        ApplyTransformedStrokes(action.transformed, true);
        break;
    }
    undoStack_.push_back(std::move(action));
    SyncHistoryFlags();
    RefreshSnapIndicator();

    if (inkTarget != nullptr) {
        if (needsReplay_) {
            ReplayAll(factory, inkTarget);
        } else if (hasReplayRegion_) {
            ReplayRegion(factory, inkTarget);
        }
        inkTargetSynced_ = !needsReplay_ && !hasReplayRegion_ && pendingCommits_.empty() &&
                           !HasUnflushedSegments() && !selectionHidden_ && !drawing_;
    }
    return true;
}

bool StrokeEngine::ClearAll(ID2D1BitmapRenderTarget* inkTarget)
{
    if (!IsDrawing() && completedStrokes_.empty()) {
        return false;
    }

    DiscardActiveStroke();
    SetSelection({});
    completedStrokes_.clear();
    undoStack_.clear();
    redoStack_.clear();
    pendingCommits_.clear();
    SyncHistoryFlags();
    RefreshSnapIndicator();

    needsReplay_ = true; // replaying an empty history == clearing
    hasReplayRegion_ = false;
    pendingFullRedraw_ = true;
    inkTargetSynced_ = false;
    if (inkTarget != nullptr &&
        RunInkSession(inkTarget, [inkTarget](ID2D1DeviceContext*, ID2D1SolidColorBrush*) {
            inkTarget->Clear(kTransparent);
        })) {
        needsReplay_ = false;
        inkTargetSynced_ = true;
    }
    return true;
}

// ============================================================================
// Per-frame flush
// ============================================================================

DirtyUpdate StrokeEngine::FlushToInkTarget(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget)
{
    if (inkTarget != nullptr) {
        const bool needDragBitmap = ShowsDraggedGroup() || UsesScaledBitmapPreview();
        if (needDragBitmap && !dragGroupCacheTried_ && inkTargetSynced_ && !needsReplay_ &&
            pendingCommits_.empty() && !HasUnflushedSegments() && !drawing_) {
            TryCaptureDragGroupFromInkTarget(inkTarget);
        }
        if (hasReplayRegion_ && !pendingCommits_.empty() && !needsReplay_) {
            // The region replay redraws every completed stroke it reaches,
            // just-committed ones included; drawing those again on top would
            // double-blend their edges (and any translucent ink). Rebuild them
            // as part of the region instead.
            for (const PendingCommit& pc : pendingCommits_) {
                if (pc.strokeIndex < completedStrokes_.size()) {
                    pendingReplayRegion_ =
                        UnionRect(pendingReplayRegion_, CachedBounds(completedStrokes_[pc.strokeIndex], dpiScale_));
                }
            }
            pendingCommits_.clear();
        }
        if (needsReplay_) {
            ReplayAll(factory, inkTarget);
        } else {
            if (hasReplayRegion_) {
                ReplayRegion(factory, inkTarget); // on failure escalates to a full replay next frame
            }
            if (!needsReplay_ && (!pendingCommits_.empty() || HasUnflushedSegments())) {
                DrawPendingInk(factory, inkTarget);
            }
        }
        inkTargetSynced_ = !needsReplay_ && !hasReplayRegion_ && pendingCommits_.empty() &&
                           !HasUnflushedSegments() && !selectionHidden_ && !drawing_;
        if (!selectedIndices_.empty() && !selectionAuraCacheTried_ && !ShowsScaledGroup()) {
            ComPtr<ID2D1Factory> factoryHolder;
            EnsureSelectionAuraCache(inkTarget, ResolveFactory(factory, inkTarget, factoryHolder));
        }
        if (needDragBitmap && !dragGroupCacheTried_) {
            ComPtr<ID2D1Factory> factoryHolder;
            EnsureDragGroupCache(inkTarget, ResolveFactory(factory, inkTarget, factoryHolder),
                                 /*allowDownsample=*/UsesScaledBitmapPreview());
        }
        if (ShowsLassoLoop() && lassoPreSelectDirty_) {
            ComPtr<ID2D1Factory> factoryHolder;
            UpdateLivePreSelection(inkTarget, ResolveFactory(factory, inkTarget, factoryHolder));
        }
    }

    DirtyUpdate update;
    if (pendingFullRedraw_) {
        update.needsRender = true;
        update.fullRedraw = true;
    } else if (hasPendingDirty_) {
        const float w = static_cast<float>(canvasWidth_);
        const float h = static_cast<float>(canvasHeight_);
        const float left = std::clamp(std::floor(pendingDirtyRect_.left), 0.0f, w);
        const float top = std::clamp(std::floor(pendingDirtyRect_.top), 0.0f, h);
        const float right = std::clamp(std::ceil(pendingDirtyRect_.right), 0.0f, w);
        const float bottom = std::clamp(std::ceil(pendingDirtyRect_.bottom), 0.0f, h);
        if (right > left && bottom > top) {
            update.needsRender = true;
            update.dirtyRect.left = static_cast<LONG>(left);
            update.dirtyRect.top = static_cast<LONG>(top);
            update.dirtyRect.right = static_cast<LONG>(right);
            update.dirtyRect.bottom = static_cast<LONG>(bottom);
        }
    }

    pendingFullRedraw_ = false;
    hasPendingDirty_ = false;
    pendingDirtyRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    return update;
}

void StrokeEngine::RenderLiveOverlay(ID2D1Factory1* factory, ID2D1DeviceContext* canvasContext,
                                     const D2D1_RECT_F* clipRect) const
{
    if (canvasContext == nullptr) {
        return;
    }
    const bool showRing = state_.tool == ToolType::Eraser && cursorVisible_ && !hardwareEraserRing_;
    if (!drawing_ && !showRing && !snapIndicatorVisible_ && !virtualCursorVisible_ && !HasSelectionOverlay()) {
        return;
    }

    ID2D1RenderTarget* target = canvasContext;
    ComPtr<ID2D1Factory> factoryHolder;
    ID2D1Factory* baseFactory = ResolveFactory(factory, target, factoryHolder);

    ComPtr<ID2D1SolidColorBrush> brush;
    const HRESULT hr = target->CreateSolidColorBrush(kTransparent, &brush);
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: CreateSolidColorBrush (overlay)", hr);
        return;
    }

    DrawContext dc;
    dc.factory = baseFactory;
    dc.target = target;
    dc.brush = brush.Get();
    dc.style = EnsureStrokeStyle(baseFactory);
    dc.dashedStyle = (drawing_ && activeStroke_.dashed) ? EnsureDashedStrokeStyle(baseFactory) : nullptr;
    dc.dpiScale = dpiScale_;

    if (drawing_) {
        const Stroke& s = activeStroke_;
        if (IsStraightLineMode()) {
            const std::array<D2D1_POINT_2F, 2> line{ startPoint_, currentPoint_ };
            DrawStroke(dc, s, line);
        } else if (IsShapeTool(s.tool)) {
            const std::array<D2D1_POINT_2F, 2> shape{ startPoint_, ResolveActiveShapeEnd() };
            DrawStroke(dc, s, shape);
        } else if (s.tool == ToolType::Highlighter) {
            // Visible runs share one geometry (or opacity layer) => uniform translucency inside the clip.
            PointSpan pts = s.points;
            PressureSpan pressures = s.pressures;
            if (tentativeValid_ && !s.points.empty()) {
                liveOverlayPts_.assign(s.points.begin(), s.points.end());
                liveOverlayPts_.push_back(tentativePoint_);
                pts = liveOverlayPts_;
                if (!s.pressures.empty() && s.pressures.size() == s.points.size()) {
                    liveOverlayPressures_.assign(s.pressures.begin(), s.pressures.end());
                    liveOverlayPressures_.push_back(tentativePressure_);
                    pressures = liveOverlayPressures_;
                }
            }
            brush->SetColor(s.color);
            DrawFreehandClipped(dc, s.width, s.smoothed, pts, pressures, clipRect);
        } else if (s.tool == ToolType::Pen && !s.points.empty()) {
            // Live tail (plus optional provisional tip) not yet baked into the ink layer.
            brush->SetColor(s.color);
            const size_t n = s.points.size() - 1;
            const bool hasP = !s.pressures.empty() && s.pressures.size() == s.points.size();
            if (tentativeValid_) {
                if (n == 0) {
                    if (hasP) {
                        const std::array<D2D1_POINT_2F, 2> spanPts{ s.points[0], tentativePoint_ };
                        const std::array<float, 2> spanP{ s.pressures[0], tentativePressure_ };
                        DrawPressureSegments(dc, s.width, false, spanPts, spanP, 0, 1, true);
                    } else {
                        DrawRoundLine(dc, s.points[0], tentativePoint_, s.width, dc.style);
                    }
                } else {
                    const std::array<D2D1_POINT_2F, 3> spanPts{ s.points[n - 1], s.points[n], tentativePoint_ };
                    if (hasP) {
                        const std::array<float, 3> spanP{ s.pressures[n - 1], s.pressures[n], tentativePressure_ };
                        DrawPressureSegments(dc, s.width, s.smoothed, spanPts, spanP, 1, 2, true);
                    } else {
                        DrawSegments(dc, s.width, s.smoothed, spanPts, 1, 2, true);
                    }
                }
            } else if (n == 0) {
                DrawDot(dc, s.points[0], hasP ? PressureWidth(s.width, s.pressures[0]) : s.width);
            } else if (hasP) {
                DrawPressureSegments(dc, s.width, s.smoothed, s.points, s.pressures, n, n, true);
            } else {
                DrawRoundLine(dc, Mid(s.points[n - 1], s.points[n]), s.points[n], s.width, dc.style);
            }
        }
    }

    if (HasSelectionOverlay()) {
        DrawSelectionOverlay(baseFactory, canvasContext, brush.Get(), dc.style);
    }

    if (showRing) {
        const float r = EraserRingRadius();
        const D2D1_ELLIPSE ring = D2D1::Ellipse(cursorPos_, r, r);
        if (config_.eraserWholeStroke) {
            ID2D1StrokeStyle* dashed = EnsureDashedStrokeStyle(baseFactory);
            brush->SetColor(kWholeRingHaloColor);
            target->DrawEllipse(ring, brush.Get(), kRingHaloWidth, dashed);
            brush->SetColor(kWholeRingInnerColor);
            target->DrawEllipse(ring, brush.Get(), kRingInnerWidth, dashed);
        } else {
            brush->SetColor(kRingHaloColor);
            target->DrawEllipse(ring, brush.Get(), kRingHaloWidth);
            brush->SetColor(kRingInnerColor);
            target->DrawEllipse(ring, brush.Get(), kRingInnerWidth);
        }
    }

    if (snapIndicatorVisible_) {
        DrawSnapIndicator(canvasContext, brush.Get(), dc.style);
    }

    // Topmost: the software cursor sits above ink, previews and the ring.
    if (virtualCursorVisible_) {
        DrawVirtualCursor(canvasContext, brush.Get());
    }
}

void StrokeEngine::DrawVirtualCursor(ID2D1DeviceContext* context, ID2D1SolidColorBrush* brush) const
{
    if (state_.tool == ToolType::Eraser) {
        // Same white-core / black-rim dot as the system eraser cursor,
        // concentric with the ring (both use the exact sub-pixel position).
        const float outer = EraserDotRadius(dpiScale_);
        brush->SetColor(kCursorRimColor);
        context->FillEllipse(D2D1::Ellipse(virtualCursorPos_, outer, outer), brush);
        const float inner = outer * kEraserDotCoreRatio;
        brush->SetColor(kCursorCoreColor);
        context->FillEllipse(D2D1::Ellipse(virtualCursorPos_, inner, inner), brush);
        return;
    }

    // Precision crosshair: black rim first, then the 1 px (DPI-scaled) white
    // core, all on whole-pixel edges with antialiasing off for crisp lines.
    const CrosshairLayout layout = ComputeCrosshairLayout(virtualCursorPos_, dpiScale_);
    const D2D1_ANTIALIAS_MODE previousMode = context->GetAntialiasMode();
    context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    brush->SetColor(kCursorRimColor);
    for (const D2D1_RECT_F& arm : layout.arms) {
        context->FillRectangle(Inflate(arm, kCrossOutlinePx), brush);
    }
    brush->SetColor(kCursorCoreColor);
    for (const D2D1_RECT_F& arm : layout.arms) {
        context->FillRectangle(arm, brush);
    }
    context->SetAntialiasMode(previousMode);
}

bool StrokeEngine::HasPendingUpdate() const noexcept
{
    return hasPendingDirty_ || pendingFullRedraw_ || needsReplay_ || hasReplayRegion_ || !pendingCommits_.empty() ||
           HasUnflushedSegments();
}

bool StrokeEngine::IsDrawing() const noexcept
{
    return drawing_ || selectionDrag_ != SelectionDrag::None;
}

size_t StrokeEngine::GetStrokeCount() const noexcept
{
    return completedStrokes_.size();
}

// ============================================================================
// Lasso selection
// ============================================================================

bool StrokeEngine::HasSelection() const noexcept
{
    return !selectedIndices_.empty();
}

size_t StrokeEngine::GetSelectedCount() const noexcept
{
    return selectedIndices_.size();
}

bool StrokeEngine::HasClipboard() const noexcept
{
    return !clipboardStrokes_.empty();
}

bool StrokeEngine::IsPointInSelection(D2D1_POINT_2F pt) const noexcept
{
    return !selectedIndices_.empty() && IsFinitePoint(pt) && PointInRect(pt, SelectionBox());
}

SelectionHandle StrokeEngine::HitTestSelectionHandle(D2D1_POINT_2F pt) const noexcept
{
    if (selectedIndices_.empty() || !IsFinitePoint(pt)) {
        return SelectionHandle::None;
    }
    const D2D1_RECT_F box = SelectionBox();
    const float boxW = std::max(0.0f, box.right - box.left);
    const float boxH = std::max(0.0f, box.bottom - box.top);
    const float outer = kSelectionHandleOuterDip * dpiScale_;
    const float inner = std::min(kSelectionHandleInnerDip * dpiScale_, std::min(boxW, boxH) * 0.25f);

    struct Corner {
        SelectionHandle handle;
        float cx;
        float cy;
        float inX;
        float inY;
    };
    const std::array<Corner, 4> corners{{
        { SelectionHandle::TopLeft, box.left, box.top, 1.0f, 1.0f },
        { SelectionHandle::TopRight, box.right, box.top, -1.0f, 1.0f },
        { SelectionHandle::BottomRight, box.right, box.bottom, -1.0f, -1.0f },
        { SelectionHandle::BottomLeft, box.left, box.bottom, 1.0f, -1.0f },
    }};

    SelectionHandle best = SelectionHandle::None;
    float bestDistSq = 0.0f;
    for (const Corner& c : corners) {
        const float dx = pt.x - c.cx;
        const float dy = pt.y - c.cy;
        const float ix = dx * c.inX;
        const float iy = dy * c.inY;
        if (ix >= -outer && ix <= inner && iy >= -outer && iy <= inner) {
            const float distSq = dx * dx + dy * dy;
            if (best == SelectionHandle::None || distSq < bestDistSq) {
                best = c.handle;
                bestDistSq = distSq;
            }
        }
    }
    return best;
}

bool StrokeEngine::IsSelecting() const noexcept
{
    return selectionDrag_ != SelectionDrag::None;
}

bool StrokeEngine::IsDraggingSelection() const noexcept
{
    return selectionDrag_ == SelectionDrag::Move || selectionDrag_ == SelectionDrag::Clone;
}

bool StrokeEngine::IsScalingSelection() const noexcept
{
    return selectionDrag_ == SelectionDrag::Scale;
}

SelectionHandle StrokeEngine::ActiveScaleHandle() const noexcept
{
    if (selectionDrag_ != SelectionDrag::Scale || scaleHandle_ == SelectionHandle::None) {
        return SelectionHandle::None;
    }
    bool isRight = (scaleHandle_ == SelectionHandle::TopRight || scaleHandle_ == SelectionHandle::BottomRight);
    bool isBottom = (scaleHandle_ == SelectionHandle::BottomLeft || scaleHandle_ == SelectionHandle::BottomRight);
    if (ShowsScaledGroup()) {
        if (scaleSx_ < 0.0f) {
            isRight = !isRight;
        }
        if (scaleSy_ < 0.0f) {
            isBottom = !isBottom;
        }
    }
    if (isRight) {
        return isBottom ? SelectionHandle::BottomRight : SelectionHandle::TopRight;
    }
    return isBottom ? SelectionHandle::BottomLeft : SelectionHandle::TopLeft;
}

D2D1_RECT_F StrokeEngine::GetSelectionBox() const noexcept
{
    if (selectedIndices_.empty()) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    return CurrentSelectionBox();
}

bool StrokeEngine::SelectAll()
{
    if (IsSelecting()) {
        CancelSelectionDrag();
    }
    SetTool(ToolType::Lasso); // commits any ink stroke in progress first
    std::vector<size_t> all;
    all.reserve(completedStrokes_.size());
    for (size_t i = 0; i < completedStrokes_.size(); ++i) {
        if (completedStrokes_[i].tool != ToolType::Eraser) {
            all.push_back(i);
        }
    }
    if (all == selectedIndices_) {
        return false;
    }
    SetSelection(std::move(all));
    return true;
}

bool StrokeEngine::ClearSelection()
{
    const bool dragging = selectionDrag_ != SelectionDrag::None;
    const bool hadSelection = !selectedIndices_.empty();
    CancelSelectionDrag();
    if (hadSelection) {
        SetSelection({});
    }
    return dragging || hadSelection;
}

bool StrokeEngine::NudgeSelection(float dx, float dy)
{
    dx = std::round(dx);
    dy = std::round(dy);
    if (selectedIndices_.empty() || IsSelecting() || !std::isfinite(dx) || !std::isfinite(dy) ||
        (dx == 0.0f && dy == 0.0f)) {
        return false;
    }
    TranslateStrokes(selectedIndices_, dx, dy, true);
    HistoryAction action;
    action.kind = HistoryAction::Kind::MoveStrokes;
    action.indices = selectedIndices_;
    action.dx = dx;
    action.dy = dy;
    PushHistory(std::move(action));
    // Same selected strokes shifted by whole pixels: keep the cached aura.
    const ComPtr<ID2D1Bitmap> keptAura = selectionAuraBitmap_;
    const D2D1_RECT_F keptRect = OffsetRect(selectionAuraRect_, dx, dy);
    const bool keptTried = selectionAuraCacheTried_;
    SetSelection(selectedIndices_); // re-derives the moved selection box
    if (keptAura) {
        selectionAuraBitmap_ = keptAura;
        selectionAuraRect_ = keptRect;
        selectionAuraCacheTried_ = keptTried;
    }
    return true;
}

bool StrokeEngine::DuplicateSelection()
{
    if (selectedIndices_.empty() || IsSelecting()) {
        return false;
    }
    // Step down-right, or back up / left on any axis that would leave the canvas.
    const float step = std::round(kDuplicateOffsetDip * dpiScale_);
    const float dx = (selectionBounds_.right + step > static_cast<float>(canvasWidth_)) ? -step : step;
    const float dy = (selectionBounds_.bottom + step > static_cast<float>(canvasHeight_)) ? -step : step;
    AppendStrokes(CopySelectedStrokes(), dx, dy);
    return true;
}

bool StrokeEngine::CopySelection()
{
    if (selectedIndices_.empty()) {
        return false;
    }
    clipboardStrokes_ = CopySelectedStrokes();
    pasteSerial_ = 0;
    SyncHistoryFlags();
    return true;
}

bool StrokeEngine::CutSelection()
{
    return CopySelection() && DeleteSelection();
}

bool StrokeEngine::PasteClipboard(const D2D1_POINT_2F* targetCenter)
{
    if (clipboardStrokes_.empty()) {
        return false;
    }
    if (IsSelecting()) {
        CancelSelectionDrag();
    }
    SetTool(ToolType::Lasso); // commits any ink stroke in progress first

    D2D1_RECT_F source = CachedBounds(clipboardStrokes_.front(), dpiScale_);
    for (const Stroke& stroke : clipboardStrokes_) {
        source = UnionRect(source, CachedBounds(stroke, dpiScale_));
    }
    const float w = static_cast<float>(canvasWidth_);
    const float h = static_cast<float>(canvasHeight_);
    float dx = 0.0f;
    float dy = 0.0f;
    if (targetCenter != nullptr && IsFinitePoint(*targetCenter) && targetCenter->x >= 0.0f &&
        targetCenter->y >= 0.0f && targetCenter->x <= w && targetCenter->y <= h) {
        dx = targetCenter->x - (source.left + source.right) * 0.5f;
        dy = targetCenter->y - (source.top + source.bottom) * 0.5f;
        pasteSerial_ = 0;
    } else {
        ++pasteSerial_;
        dx = dy = kDuplicateOffsetDip * dpiScale_ * static_cast<float>(pasteSerial_);
    }
    // Keep the group on the canvas; when it is larger, its top-left wins.
    if (w > 0.0f && h > 0.0f) {
        dx = std::max(std::min(dx, w - source.right), -source.left);
        dy = std::max(std::min(dy, h - source.bottom), -source.top);
    }
    AppendStrokes(clipboardStrokes_, std::round(dx), std::round(dy));
    return true;
}

bool StrokeEngine::DeleteSelection()
{
    if (IsSelecting()) {
        CancelSelectionDrag();
    }
    if (selectedIndices_.empty()) {
        return false;
    }
    const std::vector<size_t> indices = selectedIndices_;
    SetSelection({});
    HistoryAction action;
    action.kind = HistoryAction::Kind::EraseStrokes;
    action.removed.reserve(indices.size());
    for (auto it = indices.rbegin(); it != indices.rend(); ++it) {
        if (*it >= completedStrokes_.size()) {
            continue;
        }
        RequestRegionReplay(CachedBounds(completedStrokes_[*it], dpiScale_));
        RemovedStroke item;
        item.index = *it;
        item.stroke = std::move(completedStrokes_[*it]);
        completedStrokes_.erase(completedStrokes_.begin() + static_cast<std::ptrdiff_t>(*it));
        action.removed.push_back(std::move(item));
    }
    PushHistory(std::move(action));
    return true;
}

void StrokeEngine::BeginSelectionDrag(D2D1_POINT_2F pt, bool shiftHeld, bool altHeld)
{
    dragStart_ = pt;
    dragCurrent_ = pt;
    dragTravel_ = 0.0f;
    dragShift_ = shiftHeld;
    if (const SelectionHandle handle = HitTestSelectionHandle(pt); handle != SelectionHandle::None) {
        selectionDrag_ = SelectionDrag::Scale;
        scaleHandle_ = handle;
        scaleStartGeomBounds_ = ComputeSelectionGeomBounds();
        switch (handle) {
        case SelectionHandle::TopLeft:
            scaleAnchor_ = D2D1::Point2F(scaleStartGeomBounds_.right, scaleStartGeomBounds_.bottom);
            break;
        case SelectionHandle::TopRight:
            scaleAnchor_ = D2D1::Point2F(scaleStartGeomBounds_.left, scaleStartGeomBounds_.bottom);
            break;
        case SelectionHandle::BottomRight:
            scaleAnchor_ = D2D1::Point2F(scaleStartGeomBounds_.left, scaleStartGeomBounds_.top);
            break;
        case SelectionHandle::BottomLeft:
        default:
            scaleAnchor_ = D2D1::Point2F(scaleStartGeomBounds_.right, scaleStartGeomBounds_.top);
            break;
        }
        scaleSx_ = 1.0f;
        scaleSy_ = 1.0f;
        scaledVisualBounds_ = selectionVisualBounds_;
        scaledStrokeBounds_ = selectionBounds_;
        scaleEdgePadL_ = scaleStartGeomBounds_.left - selectionVisualBounds_.left;
        scaleEdgePadR_ = selectionVisualBounds_.right - scaleStartGeomBounds_.right;
        scaleEdgePadT_ = scaleStartGeomBounds_.top - selectionVisualBounds_.top;
        scaleEdgePadB_ = selectionVisualBounds_.bottom - scaleStartGeomBounds_.bottom;
        scaleBitmapSourceRect_ =
            D2D1::RectF(std::floor(selectionBounds_.left), std::floor(selectionBounds_.top),
                        std::ceil(selectionBounds_.right), std::ceil(selectionBounds_.bottom));

        float maxPad = StrokePad(EffectiveMaxWidth(1.0f, false));
        size_t totalPoints = 0;
        size_t complexityCost = 0;
        for (const size_t idx : selectedIndices_) {
            if (idx >= completedStrokes_.size()) {
                continue;
            }
            const Stroke& s = completedStrokes_[idx];
            const float effWidth = EffectiveMaxWidth(s.width, !s.pressures.empty());
            float pad = StrokePad(effWidth);
            if (s.tool == ToolType::Arrow) {
                pad += ArrowHeadLength(s.width, dpiScale_);
            }
            maxPad = std::max(maxPad, pad);
            totalPoints += s.points.size();
            const bool heavy = !s.pressures.empty() || s.tool == ToolType::Highlighter ||
                               (s.tool == ToolType::Rectangle && s.cornerRadius > kMinCornerRadius);
            complexityCost += heavy ? 6u : 1u;
        }
        scaleMaxStrokePad_ = maxPad;
        scaleUseBitmapPreview_ =
            complexityCost > kScaleLiveVectorMaxCost || totalPoints > kScaleLiveVectorMaxPoints;
    } else if (IsPointInSelection(pt)) {
        selectionDrag_ = altHeld ? SelectionDrag::Clone : SelectionDrag::Move;
    } else {
        selectionDrag_ = SelectionDrag::Lasso;
        lassoAdditive_ = shiftHeld;
        lassoPoints_.assign(1, pt);
        lassoRun_.clear();
        lassoBounds_ = D2D1::RectF(pt.x, pt.y, pt.x, pt.y);
        lassoPreSelectDirty_ = false;
    }
    RefreshSelectionOverlay();
}

void StrokeEngine::UpdateSelectionDrag(D2D1_POINT_2F pt, bool shiftHeld)
{
    dragCurrent_ = pt;
    dragShift_ = shiftHeld;
    dragTravel_ = std::max(dragTravel_, Distance(dragStart_, pt));
    if (selectionDrag_ == SelectionDrag::Lasso) {
        D2D1_RECT_F changed{};
        const bool moved = ExtendLasso(pt, changed);
        if (moved && ShowsLassoLoop()) {
            lassoPreSelectDirty_ = true;
        }
        RefreshSelectionOverlay(moved ? &changed : nullptr);
        return;
    }
    if (selectionDrag_ == SelectionDrag::Scale) {
        if (DragEngaged()) {
            SetSelectionHidden(true);
            UpdateScaleTransform();
        }
        RefreshSelectionOverlay();
        return;
    }
    if (selectionDrag_ == SelectionDrag::Move && DragEngaged()) {
        SetSelectionHidden(true); // one region replay; every later frame is overlay-only
    }
    RefreshSelectionOverlay();
}

// Moves the loop's live tip to `pt`. The tip slides along while every raw
// sample since the last fixed vertex stays within kLassoSimplifyToleranceDip
// of the chord to it; otherwise the old tip becomes a fixed vertex. Returns
// false when nothing moved; else `changed` bounds the old and new tip, the
// vertex before them and the loop's start: the only pixels the loop's
// outline and its even-odd fill can have changed (see RefreshSelectionOverlay()).
bool StrokeEngine::ExtendLasso(D2D1_POINT_2F pt, D2D1_RECT_F& changed)
{
    const D2D1_POINT_2F tip = lassoPoints_.back();
    if (pt.x == tip.x && pt.y == tip.y) {
        return false;
    }
    const size_t n = lassoPoints_.size();
    const D2D1_POINT_2F anchor = lassoPoints_[n >= 2 ? n - 2 : 0];
    const std::array<D2D1_POINT_2F, 4> touched{ lassoPoints_.front(), anchor, tip, pt };
    changed = PointsBounds(touched, 0, touched.size() - 1, 0.0f);

    const float tolerance = kLassoSimplifyToleranceDip * dpiScale_;
    const bool slideTip = n >= 2 && lassoRun_.size() < kLassoMaxRun &&
                          std::all_of(lassoRun_.begin(), lassoRun_.end(), [&](D2D1_POINT_2F q) {
                              return PointToSegmentDistSq(q, anchor, pt) <= tolerance * tolerance;
                          });
    if (slideTip) {
        lassoPoints_.back() = pt;
        lassoRun_.push_back(pt);
    } else {
        lassoPoints_.push_back(pt);
        lassoRun_.assign(1, pt);
    }
    lassoBounds_ = UnionRect(lassoBounds_, D2D1::RectF(pt.x, pt.y, pt.x, pt.y));
    return true;
}

void StrokeEngine::EndSelectionDrag(D2D1_POINT_2F pt, bool shiftHeld)
{
    UpdateSelectionDrag(pt, shiftHeld); // the loop's tip, and so its closing edge, is now the release point
    const SelectionDrag drag = selectionDrag_;
    const bool engaged = DragEngaged();
    const D2D1_POINT_2F offset = DragOffset();
    const bool moved = offset.x != 0.0f || offset.y != 0.0f;
    const D2D1_POINT_2F anchor = scaleAnchor_;
    const float sx = scaleSx_;
    const float sy = scaleSy_;
    const bool scaled = engaged && (std::fabs(sx - 1.0f) > 1e-5f || std::fabs(sy - 1.0f) > 1e-5f);
    selectionDrag_ = SelectionDrag::None;
    scaleHandle_ = SelectionHandle::None;
    scaleUseBitmapPreview_ = false;
    scaleSx_ = 1.0f;
    scaleSy_ = 1.0f;

    switch (drag) {
    case SelectionDrag::Lasso:
        if (engaged) {
            std::vector<size_t> next = lassoAdditive_ ? selectedIndices_ : std::vector<size_t>{};
            std::vector<D2D1_POINT_2F> scratch;
            const LassoPolygon lasso(lassoPoints_, PointsBounds(lassoPoints_, 0, lassoPoints_.size() - 1, 0.0f));
            for (size_t i = 0; i < completedStrokes_.size(); ++i) {
                const bool already = lassoAdditive_ && IsSelected(i);
                if (!already && StrokeTouchesPolygon(completedStrokes_[i], dpiScale_, lasso, scratch)) {
                    next.push_back(i);
                }
            }
            SetSelection(std::move(next));
        } else {
            FinishClickSelect(pt, shiftHeld, false);
        }
        break;
    case SelectionDrag::Move:
        if (!engaged) {
            FinishClickSelect(pt, shiftHeld, true);
        } else if (moved) {
            // The old area was already rebuilt without the group when the drag
            // engaged; only the drop area needs the moved strokes replayed.
            selectionHidden_ = false;
            TranslateStrokes(selectedIndices_, offset.x, offset.y, false);
            HistoryAction action;
            action.kind = HistoryAction::Kind::MoveStrokes;
            action.indices = selectedIndices_;
            action.dx = offset.x;
            action.dy = offset.y;
            PushHistory(std::move(action));
            // Same selected strokes shifted by whole pixels: keep the cached aura.
            const ComPtr<ID2D1Bitmap> keptAura = selectionAuraBitmap_;
            const D2D1_RECT_F keptRect = OffsetRect(selectionAuraRect_, offset.x, offset.y);
            const bool keptTried = selectionAuraCacheTried_;
            SetSelection(selectedIndices_);
            if (keptAura) {
                selectionAuraBitmap_ = keptAura;
                selectionAuraRect_ = keptRect;
                selectionAuraCacheTried_ = keptTried;
            }
        } else {
            SetSelectionHidden(false);
        }
        break;
    case SelectionDrag::Clone:
        if (!engaged) {
            FinishClickSelect(pt, shiftHeld, true);
        } else if (moved) {
            AppendStrokes(CopySelectedStrokes(), offset.x, offset.y);
        }
        break;
    case SelectionDrag::Scale:
        if (!engaged || !scaled) {
            SetSelectionHidden(false);
        } else {
            // The old bounds were queued for replay when hiding the selection.
            selectionHidden_ = false;
            HistoryAction action;
            action.kind = HistoryAction::Kind::ScaleStrokes;
            action.transformed.reserve(selectedIndices_.size());
            for (const size_t idx : selectedIndices_) {
                if (idx >= completedStrokes_.size()) {
                    continue;
                }
                Stroke& stroke = completedStrokes_[idx];
                TransformedStroke entry;
                entry.index = idx;
                entry.beforePoints = stroke.points;
                for (D2D1_POINT_2F& p : stroke.points) {
                    p = ScalePoint(p, anchor, sx, sy);
                }
                stroke.bounds = ComputeStrokeBounds(stroke, dpiScale_);
                RequestRegionReplay(stroke.bounds);
                entry.afterPoints = stroke.points;
                action.transformed.push_back(std::move(entry));
            }
            if (!action.transformed.empty()) {
                PushHistory(std::move(action));
            }
            SetSelection(selectedIndices_);
        }
        break;
    case SelectionDrag::None:
    default:
        break;
    }
    if (preSelectAuraValid_) {
        AddDirty(preSelectAuraRect_);
    }
    lassoPoints_.clear();
    lassoRun_.clear();
    ReleaseDragGroupCache();
    ReleasePreSelectAuraCache();
    RefreshSelectionOverlay();
    SyncHistoryFlags();
}

void StrokeEngine::CancelSelectionDrag()
{
    if (selectionDrag_ == SelectionDrag::None) {
        return;
    }
    if (preSelectAuraValid_) {
        AddDirty(preSelectAuraRect_);
    }
    selectionDrag_ = SelectionDrag::None;
    scaleHandle_ = SelectionHandle::None;
    scaleUseBitmapPreview_ = false;
    scaleSx_ = 1.0f;
    scaleSy_ = 1.0f;
    lassoPoints_.clear();
    lassoRun_.clear();
    ReleaseDragGroupCache();
    ReleasePreSelectAuraCache();
    SetSelectionHidden(false);
    RefreshSelectionOverlay();
}

// A click (drag shorter than the travel threshold) picks the topmost stroke
// under the cursor. Inside the current selection box a miss, or a click on a
// stroke that is already selected, keeps the group intact.
void StrokeEngine::FinishClickSelect(D2D1_POINT_2F pt, bool shiftHeld, bool insideSelection)
{
    const int hit = HitTopmostStroke(pt);
    if (shiftHeld) {
        if (hit < 0) {
            return;
        }
        std::vector<size_t> next = selectedIndices_;
        const auto it = std::lower_bound(next.begin(), next.end(), static_cast<size_t>(hit));
        if (it != next.end() && *it == static_cast<size_t>(hit)) {
            next.erase(it);
        } else {
            next.insert(it, static_cast<size_t>(hit));
        }
        SetSelection(std::move(next));
        return;
    }
    if (hit < 0) {
        if (!insideSelection) {
            SetSelection({});
        }
        return;
    }
    if (!(insideSelection && IsSelected(static_cast<size_t>(hit)))) {
        SetSelection({ static_cast<size_t>(hit) });
    }
}

bool StrokeEngine::DragEngaged() const noexcept
{
    return selectionDrag_ != SelectionDrag::None && dragTravel_ >= kSelectClickTravelDip * dpiScale_;
}

// Translation of a move / clone drag. Whole physical pixels only: a moved
// stroke then rasterizes with the exact anti-aliasing it had (no re-blurred
// edges), and undo / redo add and subtract integers, which stays pixel-exact.
D2D1_POINT_2F StrokeEngine::DragOffset() const noexcept
{
    if (!IsDraggingSelection() || !DragEngaged()) {
        return D2D1::Point2F(0.0f, 0.0f);
    }
    float dx = dragCurrent_.x - dragStart_.x;
    float dy = dragCurrent_.y - dragStart_.y;
    if (dragShift_) {
        // Constrain to horizontal, vertical or 45 degrees (tan 67.5 = 2.414).
        constexpr float kAxisRatio = 2.41421356f;
        const float ax = std::fabs(dx);
        const float ay = std::fabs(dy);
        if (ax > ay * kAxisRatio) {
            dy = 0.0f;
        } else if (ay > ax * kAxisRatio) {
            dx = 0.0f;
        } else {
            const float m = (ax + ay) * 0.5f;
            dx = std::copysign(m, dx);
            dy = std::copysign(m, dy);
        }
    }
    return D2D1::Point2F(std::round(dx), std::round(dy));
}

int StrokeEngine::HitTopmostStroke(D2D1_POINT_2F pt) const
{
    const float radius = kSelectPickRadiusDip * dpiScale_;
    for (size_t i = completedStrokes_.size(); i > 0; --i) {
        if (HitTestStroke(completedStrokes_[i - 1], pt, pt, radius, dpiScale_)) { // never matches Eraser strokes
            return static_cast<int>(i - 1);
        }
    }
    return -1;
}

bool StrokeEngine::IsSelected(size_t index) const noexcept
{
    return std::binary_search(selectedIndices_.begin(), selectedIndices_.end(), index);
}

void StrokeEngine::SetSelection(std::vector<size_t> indices)
{
    std::sort(indices.begin(), indices.end());
    indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
    std::erase_if(indices, [this](size_t i) {
        return i >= completedStrokes_.size() || completedStrokes_[i].tool == ToolType::Eraser;
    });
    selectedIndices_ = std::move(indices);
    selectionBounds_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    selectionVisualBounds_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    const float auraRadius = kSelectionAuraOutlineDip * dpiScale_;
    for (size_t k = 0; k < selectedIndices_.size(); ++k) {
        const Stroke& stroke = completedStrokes_[selectedIndices_[k]];
        const D2D1_RECT_F b = CachedBounds(stroke, dpiScale_);
        const D2D1_RECT_F vb = TightStrokeBounds(stroke, dpiScale_, auraRadius);
        selectionBounds_ = (k == 0) ? b : UnionRect(selectionBounds_, b);
        selectionVisualBounds_ = (k == 0) ? vb : UnionRect(selectionVisualBounds_, vb);
    }
    ReleaseSelectionAuraCache();
    RefreshSelectionOverlay();
    SyncHistoryFlags();
}

void StrokeEngine::SetSelectionHidden(bool hidden)
{
    if (selectionHidden_ == hidden) {
        return;
    }
    selectionHidden_ = hidden;
    if (!selectedIndices_.empty()) {
        // Hiding leaves inkTarget_ intact until ReplayRegion clears the area on
        // the next flush, allowing FlushToInkTarget to GPU-copy it first.
        RequestRegionReplay(selectionBounds_, /*invalidatesInkSync=*/!hidden);
    }
}

// Hugs the outer contour of the per-stroke alpha outline with zero gap:
// offsetting by half the dashed border width places the border's inner edge
// flush against the aura outline.
D2D1_RECT_F StrokeEngine::SelectionBox() const noexcept
{
    return Inflate(selectionVisualBounds_, 0.5f * kSelectionBorderDip * dpiScale_);
}

D2D1_RECT_F StrokeEngine::CurrentSelectionBox() const noexcept
{
    if (ShowsScaledGroup()) {
        return Inflate(scaledVisualBounds_, 0.5f * kSelectionBorderDip * dpiScale_);
    }
    const D2D1_POINT_2F offset = DragOffset();
    return OffsetRect(SelectionBox(), offset.x, offset.y);
}

D2D1_RECT_F StrokeEngine::ComputeSelectionGeomBounds() const noexcept
{
    bool any = false;
    D2D1_RECT_F r{};
    for (const size_t idx : selectedIndices_) {
        if (idx >= completedStrokes_.size()) {
            continue;
        }
        for (const D2D1_POINT_2F& p : completedStrokes_[idx].points) {
            if (!any) {
                r = D2D1::RectF(p.x, p.y, p.x, p.y);
                any = true;
            } else {
                r.left = std::min(r.left, p.x);
                r.top = std::min(r.top, p.y);
                r.right = std::max(r.right, p.x);
                r.bottom = std::max(r.bottom, p.y);
            }
        }
    }
    return r;
}

void StrokeEngine::UpdateScaleTransform()
{
    if (selectionDrag_ != SelectionDrag::Scale || scaleHandle_ == SelectionHandle::None || selectedIndices_.empty()) {
        return;
    }

    float dirX = 1.0f;
    float dirY = 1.0f;
    switch (scaleHandle_) {
    case SelectionHandle::TopLeft:
        dirX = -1.0f;
        dirY = -1.0f;
        break;
    case SelectionHandle::TopRight:
        dirX = 1.0f;
        dirY = -1.0f;
        break;
    case SelectionHandle::BottomRight:
        dirX = 1.0f;
        dirY = 1.0f;
        break;
    case SelectionHandle::BottomLeft:
        dirX = -1.0f;
        dirY = 1.0f;
        break;
    case SelectionHandle::None:
    default:
        break;
    }

    const float geomW = std::max(0.0f, scaleStartGeomBounds_.right - scaleStartGeomBounds_.left);
    const float geomH = std::max(0.0f, scaleStartGeomBounds_.bottom - scaleStartGeomBounds_.top);
    const bool hasX = geomW >= kScaleMinGeomSpan;
    const bool hasY = geomH >= kScaleMinGeomSpan;

    const float desiredX = geomW + (dragCurrent_.x - dragStart_.x) * dirX;
    const float desiredY = geomH + (dragCurrent_.y - dragStart_.y) * dirY;
    const float minExtent = kScaleMinExtentDip * dpiScale_;

    float sx = 1.0f;
    float sy = 1.0f;
    if (!hasX && !hasY) {
        sx = 1.0f;
        sy = 1.0f;
    } else if (dragShift_) {
        // Project onto the original diagonal so near-flat strokes scale smoothly
        // without blowup and pure horizontal/vertical lines never divide by zero.
        const float diagSq = geomW * geomW + geomH * geomH;
        const float maxSpan = std::max(geomW, geomH);
        const float minU = std::min(1.0f, minExtent / maxSpan);
        float u = (diagSq > 0.0f) ? ((std::fabs(desiredX) * geomW + std::fabs(desiredY) * geomH) / diagSq) : 1.0f;
        u = std::clamp(u, minU, kScaleMaxFactor);
        sx = hasX ? ((desiredX < 0.0f) ? -u : u) : 1.0f;
        sy = hasY ? ((desiredY < 0.0f) ? -u : u) : 1.0f;
    } else {
        if (hasX) {
            const float minX = std::min(geomW, minExtent);
            sx = std::clamp(ClampSignedExtent(desiredX, minX) / geomW, -kScaleMaxFactor, kScaleMaxFactor);
        }
        if (hasY) {
            const float minY = std::min(geomH, minExtent);
            sy = std::clamp(ClampSignedExtent(desiredY, minY) / geomH, -kScaleMaxFactor, kScaleMaxFactor);
        }
    }
    scaleSx_ = std::isfinite(sx) ? sx : 1.0f;
    scaleSy_ = std::isfinite(sy) ? sy : 1.0f;

    // O(1) live bounds update so high-frequency mouse moves never rescan thousands
    // of strokes or points. Negative scale mirrors left/right or top/bottom pads.
    const D2D1_RECT_F scaledGeom = ScaleRect(scaleStartGeomBounds_, scaleAnchor_, scaleSx_, scaleSy_);
    const float padL = (scaleSx_ < 0.0f) ? scaleEdgePadR_ : scaleEdgePadL_;
    const float padR = (scaleSx_ < 0.0f) ? scaleEdgePadL_ : scaleEdgePadR_;
    const float padT = (scaleSy_ < 0.0f) ? scaleEdgePadB_ : scaleEdgePadT_;
    const float padB = (scaleSy_ < 0.0f) ? scaleEdgePadT_ : scaleEdgePadB_;
    float visL = scaledGeom.left - padL;
    float visR = scaledGeom.right + padR;
    if (visL > visR) {
        const float mid = 0.5f * (visL + visR);
        visL = mid;
        visR = mid;
    }
    float visT = scaledGeom.top - padT;
    float visB = scaledGeom.bottom + padB;
    if (visT > visB) {
        const float mid = 0.5f * (visT + visB);
        visT = mid;
        visB = mid;
    }
    scaledVisualBounds_ = D2D1::RectF(visL, visT, visR, visB);
    scaledStrokeBounds_ = Inflate(scaledGeom, scaleMaxStrokePad_);
}

bool StrokeEngine::ShowsDraggedGroup() const noexcept
{
    return (selectionDrag_ == SelectionDrag::Move && selectionHidden_) ||
           (selectionDrag_ == SelectionDrag::Clone && DragEngaged());
}

bool StrokeEngine::ShowsScaledGroup() const noexcept
{
    return selectionDrag_ == SelectionDrag::Scale && selectionHidden_;
}

bool StrokeEngine::UsesScaledBitmapPreview() const noexcept
{
    return ShowsScaledGroup() && scaleUseBitmapPreview_;
}

bool StrokeEngine::ShowsLassoLoop() const noexcept
{
    return selectionDrag_ == SelectionDrag::Lasso && DragEngaged() && lassoPoints_.size() >= 2;
}

// Bounds of the selection box (with the dragged or scaled group and per-stroke aura) as
// DrawSelectionOverlay() paints it right now.
bool StrokeEngine::ComputeSelectionBoxOverlayBounds(D2D1_RECT_F& bounds) const
{
    if (selectedIndices_.empty()) {
        return false;
    }
    const float boxReach = (kSelectionCornerWidthDip + kSelectionHaloDip) * dpiScale_ + kDirtyExtraPad;
    if (ShowsScaledGroup()) {
        const D2D1_RECT_F boxBounds = Inflate(CurrentSelectionBox(), boxReach);
        D2D1_RECT_F strokeBounds = Inflate(scaledStrokeBounds_, kDirtyExtraPad);
        if (scaleUseBitmapPreview_) {
            const D2D1_RECT_F scaledBmp = ScaleRect(scaleBitmapSourceRect_, scaleAnchor_, scaleSx_, scaleSy_);
            strokeBounds = UnionRect(strokeBounds, Inflate(scaledBmp, 2.0f + kDirtyExtraPad));
        }
        bounds = UnionRect(boxBounds, strokeBounds);
        return true;
    }
    const D2D1_POINT_2F offset = DragOffset();
    const D2D1_RECT_F boxBounds = Inflate(OffsetRect(SelectionBox(), offset.x, offset.y), boxReach);
    const D2D1_RECT_F auraBounds =
        Inflate(OffsetRect(selectionBounds_, offset.x, offset.y), kSelectionAuraPadDip * dpiScale_ + kDirtyExtraPad);
    bounds = UnionRect(boxBounds, auraBounds);
    return true;
}

float StrokeEngine::LassoOverlayPad() const noexcept
{
    return (kLassoLineDip + kSelectionHaloDip) * dpiScale_ + kDirtyExtraPad;
}

bool StrokeEngine::HasSelectionOverlay() const noexcept
{
    return boxOverlayValid_ || lassoOverlayValid_ || preSelectAuraValid_;
}

// Dirties what the selection overlay changed. Comparing overall bounds is not
// enough: a lasso vertex added inside the loop's existing bounds (the second
// half of every loop) or the dragged group appearing in place keep them
// equal, which used to freeze the loop on screen until the pointer left its
// bounds. Nothing is dirtied when nothing visible changed.
void StrokeEngine::RefreshSelectionOverlay(const D2D1_RECT_F* lassoChange)
{
    D2D1_RECT_F box{};
    const bool showBox = ComputeSelectionBoxOverlayBounds(box);
    const bool showGroup = ShowsDraggedGroup();
    const bool showScale = ShowsScaledGroup();
    const SelectionHandle activeHandle = ActiveScaleHandle();
    if (showBox != boxOverlayValid_ || showGroup != groupOverlayShown_ || showScale != scaleOverlayShown_ ||
        activeHandle != overlayScaleHandle_ ||
        (showScale && (scaleSx_ != overlayScaleSx_ || scaleSy_ != overlayScaleSy_)) ||
        (showBox && !RectEquals(box, boxOverlayBounds_))) {
        if (boxOverlayValid_) {
            AddDirty(boxOverlayBounds_);
        }
        if (showBox) {
            AddDirty(box);
        }
    }
    boxOverlayBounds_ = box;
    boxOverlayValid_ = showBox;
    groupOverlayShown_ = showGroup;
    scaleOverlayShown_ = showScale;
    overlayScaleHandle_ = activeHandle;
    overlayScaleSx_ = scaleSx_;
    overlayScaleSy_ = scaleSy_;

    const bool showLasso = ShowsLassoLoop();
    const D2D1_RECT_F lasso = Inflate(lassoBounds_, LassoOverlayPad());
    if (showLasso != lassoOverlayValid_) {
        if (lassoOverlayValid_) {
            AddDirty(lassoOverlayBounds_);
        }
        if (showLasso) {
            AddDirty(lasso);
        }
    } else if (showLasso && lassoChange != nullptr) {
        // Moving the tip replaces only the loop's last edges and its closing
        // edge; with even-odd fill the shaded area changes only inside the
        // polygon those edges form, and earlier dashes keep their phase.
        AddDirty(Inflate(*lassoChange, LassoOverlayPad()));
    }
    lassoOverlayBounds_ = lasso;
    lassoOverlayValid_ = showLasso;
}

// Fast GPU path: copies the selection region straight from `inkTarget` when it
// holds all completed strokes cleanly and no unselected stroke touches the box.
bool StrokeEngine::TryCaptureDragGroupFromInkTarget(ID2D1BitmapRenderTarget* inkTarget)
{
    if (inkTarget == nullptr || selectedIndices_.empty()) {
        return false;
    }
    ComPtr<ID2D1Bitmap> inkBitmap;
    if (FAILED(inkTarget->GetBitmap(&inkBitmap)) || !inkBitmap) {
        return false;
    }
    const D2D1_SIZE_U inkPx = inkBitmap->GetPixelSize();
    const float inkW = static_cast<float>(inkPx.width);
    const float inkH = static_cast<float>(inkPx.height);

    D2D1_RECT_F rect = D2D1::RectF(std::floor(selectionBounds_.left), std::floor(selectionBounds_.top),
                                   std::ceil(selectionBounds_.right), std::ceil(selectionBounds_.bottom));
    if (UsesScaledBitmapPreview()) {
        rect.left = std::clamp(rect.left, 0.0f, inkW);
        rect.top = std::clamp(rect.top, 0.0f, inkH);
        rect.right = std::clamp(rect.right, 0.0f, inkW);
        rect.bottom = std::clamp(rect.bottom, 0.0f, inkH);
    } else if (rect.left < 0.0f || rect.top < 0.0f || rect.right > inkW || rect.bottom > inkH) {
        return false;
    }

    const float width = rect.right - rect.left;
    const float height = rect.bottom - rect.top;
    const float maxSide = static_cast<float>(inkTarget->GetMaximumBitmapSize());
    const float canvasArea = static_cast<float>(canvasWidth_) * static_cast<float>(canvasHeight_);
    const float maxArea = kDragCacheMaxCanvasAreas * canvasArea;
    if (!(width >= 1.0f && height >= 1.0f) || width > maxSide || height > maxSide || width * height > maxArea) {
        return false;
    }

    size_t sel = 0;
    for (size_t i = 0; i < completedStrokes_.size(); ++i) {
        while (sel < selectedIndices_.size() && selectedIndices_[sel] < i) {
            ++sel;
        }
        if (sel < selectedIndices_.size() && selectedIndices_[sel] == i) {
            continue;
        }
        if (RectsIntersect(CachedBounds(completedStrokes_[i], dpiScale_), rect)) {
            return false;
        }
    }

    const UINT32 pxW = static_cast<UINT32>(width);
    const UINT32 pxH = static_cast<UINT32>(height);
    float dpiX = 96.0f;
    float dpiY = 96.0f;
    inkBitmap->GetDpi(&dpiX, &dpiY);
    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(inkBitmap->GetPixelFormat(), dpiX, dpiY);
    ComPtr<ID2D1Bitmap> copied;
    HRESULT hr = inkTarget->CreateBitmap(D2D1::SizeU(pxW, pxH), nullptr, 0, &props, &copied);
    if (FAILED(hr) || !copied) {
        DebugLogHr(L"StrokeEngine: CreateBitmap (drag group copy)", hr);
        return false;
    }

    const D2D1_POINT_2U dstOrigin = D2D1::Point2U(0, 0);
    const D2D1_RECT_U srcRect = D2D1::RectU(static_cast<UINT32>(rect.left), static_cast<UINT32>(rect.top),
                                            static_cast<UINT32>(rect.right), static_cast<UINT32>(rect.bottom));
    hr = copied->CopyFromBitmap(&dstOrigin, inkBitmap.Get(), &srcRect);
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: CopyFromBitmap (drag group)", hr);
        return false;
    }

    dragGroupBitmap_ = std::move(copied);
    dragGroupRect_ = rect;
    dragGroupCacheTried_ = true;
    return true;
}

// Renders the dragged group once into a bitmap covering its whole-pixel
// bounds. Drag offsets are whole pixels too, so blitting it with
// nearest-neighbor sampling reproduces direct drawing pixel for pixel.
void StrokeEngine::EnsureDragGroupCache(ID2D1BitmapRenderTarget* inkTarget, ID2D1Factory* factory,
                                          bool allowDownsample)
{
    dragGroupCacheTried_ = true;
    const D2D1_RECT_F rect = D2D1::RectF(std::floor(selectionBounds_.left), std::floor(selectionBounds_.top),
                                         std::ceil(selectionBounds_.right), std::ceil(selectionBounds_.bottom));
    const float width = rect.right - rect.left;
    const float height = rect.bottom - rect.top;
    const float maxSide = static_cast<float>(inkTarget->GetMaximumBitmapSize());
    const float canvasArea = static_cast<float>(canvasWidth_) * static_cast<float>(canvasHeight_);
    const float maxArea = kDragCacheMaxCanvasAreas * canvasArea;
    if (!(width >= 1.0f && height >= 1.0f)) {
        return;
    }
    UINT32 pxW = static_cast<UINT32>(width);
    UINT32 pxH = static_cast<UINT32>(height);
    if (width > maxSide || height > maxSide || width * height > maxArea) {
        if (!allowDownsample || maxSide < 1.0f || maxArea < 1.0f) {
            return;
        }
        const float sideLimit = std::min(maxSide / width, maxSide / height);
        const float areaLimit = std::sqrt(maxArea / (width * height));
        const float downsample = std::min(sideLimit, areaLimit);
        pxW = std::max<UINT32>(1u, static_cast<UINT32>(std::floor(width * downsample)));
        pxH = std::max<UINT32>(1u, static_cast<UINT32>(std::floor(height * downsample)));
    }

    const D2D1_SIZE_U pixels = D2D1::SizeU(pxW, pxH);
    const D2D1_PIXEL_FORMAT format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    ComPtr<ID2D1BitmapRenderTarget> target;
    HRESULT hr = inkTarget->CreateCompatibleRenderTarget(nullptr, &pixels, &format,
                                                         D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &target);
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: CreateCompatibleRenderTarget (drag group)", hr);
        return;
    }
    const bool dashed = std::any_of(selectedIndices_.begin(), selectedIndices_.end(),
                                    [this](size_t i) { return completedStrokes_[i].dashed; });
    const D2D1_MATRIX_3X2_F xf =
        (pxW != static_cast<UINT32>(width) || pxH != static_cast<UINT32>(height))
            ? (D2D1::Matrix3x2F::Translation(-rect.left, -rect.top) *
               D2D1::Matrix3x2F::Scale(static_cast<float>(pxW) / width, static_cast<float>(pxH) / height))
            : D2D1::Matrix3x2F::Translation(-rect.left, -rect.top);
    const bool drawn = RunInkSession(target.Get(), [&](ID2D1DeviceContext*, ID2D1SolidColorBrush* brush) {
        target->Clear(kTransparent);
        target->SetTransform(xf);
        DrawContext dc;
        dc.factory = factory;
        dc.target = target.Get();
        dc.brush = brush;
        dc.style = EnsureStrokeStyle(factory);
        dc.dashedStyle = dashed ? EnsureDashedStrokeStyle(factory) : nullptr;
        dc.dpiScale = dpiScale_;
        for (const size_t i : selectedIndices_) {
            DrawStroke(dc, completedStrokes_[i]);
        }
    });
    if (!drawn || FAILED(hr = target->GetBitmap(&dragGroupBitmap_))) {
        dragGroupBitmap_.Reset();
        return;
    }
    dragGroupRect_ = rect;
}

void StrokeEngine::ReleaseDragGroupCache() noexcept
{
    dragGroupBitmap_.Reset();
    dragGroupCacheTried_ = false;
}

// Renders the per-stroke alpha outline around the current selection once into a
// tight whole-pixel bitmap. Kept across move drags and nudges by translating its rect.
void StrokeEngine::EnsureSelectionAuraCache(ID2D1BitmapRenderTarget* inkTarget, ID2D1Factory* factory)
{
    selectionAuraCacheTried_ = true;
    const float pad = kSelectionAuraPadDip * dpiScale_;
    const D2D1_RECT_F rect =
        D2D1::RectF(std::floor(selectionBounds_.left - pad), std::floor(selectionBounds_.top - pad),
                    std::ceil(selectionBounds_.right + pad), std::ceil(selectionBounds_.bottom + pad));
    const float width = rect.right - rect.left;
    const float height = rect.bottom - rect.top;
    const float maxSide = static_cast<float>(inkTarget->GetMaximumBitmapSize());
    const float canvasArea = static_cast<float>(canvasWidth_) * static_cast<float>(canvasHeight_);
    const float maxArea = kDragCacheMaxCanvasAreas * canvasArea;
    if (!(width >= 1.0f && height >= 1.0f) || width > maxSide || height > maxSide || width * height > maxArea) {
        return;
    }

    const D2D1_SIZE_U pixels = D2D1::SizeU(static_cast<UINT32>(width), static_cast<UINT32>(height));
    const D2D1_PIXEL_FORMAT format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    ComPtr<ID2D1BitmapRenderTarget> maskTarget;
    ComPtr<ID2D1BitmapRenderTarget> expandedTarget;
    ComPtr<ID2D1BitmapRenderTarget> auraTarget;
    HRESULT hr = inkTarget->CreateCompatibleRenderTarget(nullptr, &pixels, &format,
                                                         D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &maskTarget);
    if (SUCCEEDED(hr)) {
        hr = inkTarget->CreateCompatibleRenderTarget(nullptr, &pixels, &format,
                                                     D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &expandedTarget);
    }
    if (SUCCEEDED(hr)) {
        hr = inkTarget->CreateCompatibleRenderTarget(nullptr, &pixels, &format,
                                                     D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &auraTarget);
    }
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: CreateCompatibleRenderTarget (selection outline)", hr);
        return;
    }

    const bool dashed = std::any_of(selectedIndices_.begin(), selectedIndices_.end(),
                                    [this](size_t i) { return completedStrokes_[i].dashed; });
    const auto renderMask = [&](ID2D1BitmapRenderTarget* target, float extraRadius) {
        return RunInkSession(target, [&](ID2D1DeviceContext*, ID2D1SolidColorBrush* brush) {
            target->Clear(kTransparent);
            target->SetTransform(D2D1::Matrix3x2F::Translation(-rect.left, -rect.top));
            DrawContext dc;
            dc.factory = factory;
            dc.target = target;
            dc.brush = brush;
            dc.style = EnsureStrokeStyle(factory);
            dc.dashedStyle = dashed ? EnsureDashedStrokeStyle(factory) : nullptr;
            dc.dpiScale = dpiScale_;
            for (const size_t i : selectedIndices_) {
                DrawStroke(dc, completedStrokes_[i], /*opaqueMask=*/true, extraRadius);
            }
        });
    };
    const bool maskOk = renderMask(maskTarget.Get(), 0.0f);
    const bool expandedOk = maskOk && renderMask(expandedTarget.Get(), kSelectionAuraOutlineDip * dpiScale_);
    ComPtr<ID2D1Bitmap> maskBitmap;
    ComPtr<ID2D1Bitmap> expandedBitmap;
    if (!expandedOk || FAILED(maskTarget->GetBitmap(&maskBitmap)) || !maskBitmap ||
        FAILED(expandedTarget->GetBitmap(&expandedBitmap)) || !expandedBitmap) {
        return;
    }

    if (!RenderAlphaOutlineFromMasks(auraTarget.Get(), expandedBitmap.Get(), maskBitmap.Get(),
                                     WithAlpha(kSelectionOutline, kSelectionAuraAlpha), nullptr) ||
        FAILED(auraTarget->GetBitmap(&selectionAuraBitmap_))) {
        selectionAuraBitmap_.Reset();
        return;
    }
    selectionAuraRect_ = rect;
}

void StrokeEngine::ReleaseSelectionAuraCache() noexcept
{
    selectionAuraBitmap_.Reset();
    selectionAuraCacheTried_ = false;
}

// Updates the live pre-select alpha outline for strokes currently touched by
// the active lasso loop. Runs at most once per presented frame (inside
// FlushToInkTarget) and updates only the strokes whose membership changed.
void StrokeEngine::UpdateLivePreSelection(ID2D1BitmapRenderTarget* inkTarget, ID2D1Factory* factory)
{
    lassoPreSelectDirty_ = false;
    if (!ShowsLassoLoop() || completedStrokes_.empty() || canvasWidth_ == 0 || canvasHeight_ == 0) {
        if (preSelectAuraValid_) {
            AddDirty(preSelectAuraRect_);
        }
        ReleasePreSelectAuraCache();
        return;
    }

    std::vector<size_t> next;
    std::vector<D2D1_POINT_2F> scratch;
    const LassoPolygon lasso(lassoPoints_, PointsBounds(lassoPoints_, 0, lassoPoints_.size() - 1, 0.0f));
    for (size_t i = 0; i < completedStrokes_.size(); ++i) {
        // Under Shift+Lasso, already-selected strokes keep their full selection outline.
        if (lassoAdditive_ && IsSelected(i)) {
            continue;
        }
        if (StrokeTouchesPolygon(completedStrokes_[i], dpiScale_, lasso, scratch)) {
            next.push_back(i);
        }
    }
    if (next == preSelectedIndices_) {
        return;
    }
    if (next.empty()) {
        if (preSelectAuraValid_) {
            AddDirty(preSelectAuraRect_);
        }
        ReleasePreSelectAuraCache();
        return;
    }

    const float outlinePx = kPreSelectAuraOutlineDip * dpiScale_;
    const float pad = kSelectionAuraPadDip * dpiScale_;
    const float w = static_cast<float>(canvasWidth_);
    const float h = static_cast<float>(canvasHeight_);
    const auto clampToCanvas = [w, h](const D2D1_RECT_F& r) {
        return D2D1::RectF(std::clamp(std::floor(r.left), 0.0f, w), std::clamp(std::floor(r.top), 0.0f, h),
                           std::clamp(std::ceil(r.right), 0.0f, w), std::clamp(std::ceil(r.bottom), 0.0f, h));
    };

    // Diff sorted previous vs. next membership.
    std::vector<size_t> added;
    std::vector<size_t> removed;
    size_t a = 0;
    size_t b = 0;
    while (a < preSelectedIndices_.size() || b < next.size()) {
        if (a < preSelectedIndices_.size() && (b == next.size() || preSelectedIndices_[a] < next[b])) {
            removed.push_back(preSelectedIndices_[a++]);
        } else if (b < next.size() && (a == preSelectedIndices_.size() || next[b] < preSelectedIndices_[a])) {
            added.push_back(next[b++]);
        } else {
            ++a;
            ++b;
        }
    }

    // Lazily allocate the canvas-sized mask & outline targets once strokes are touched.
    if (!preSelectMaskTarget_ || !preSelectExpandedTarget_ || !preSelectAuraTarget_) {
        const float maxSide = static_cast<float>(inkTarget->GetMaximumBitmapSize());
        if (w > maxSide || h > maxSide) {
            return;
        }
        const D2D1_SIZE_U pixels = D2D1::SizeU(canvasWidth_, canvasHeight_);
        const D2D1_PIXEL_FORMAT format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        HRESULT hr = inkTarget->CreateCompatibleRenderTarget(nullptr, &pixels, &format,
                                                             D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE,
                                                             &preSelectMaskTarget_);
        if (SUCCEEDED(hr)) {
            hr = inkTarget->CreateCompatibleRenderTarget(nullptr, &pixels, &format,
                                                         D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE,
                                                         &preSelectExpandedTarget_);
        }
        if (SUCCEEDED(hr)) {
            hr = inkTarget->CreateCompatibleRenderTarget(nullptr, &pixels, &format,
                                                         D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE,
                                                         &preSelectAuraTarget_);
        }
        if (FAILED(hr)) {
            DebugLogHr(L"StrokeEngine: CreateCompatibleRenderTarget (pre-select outline)", hr);
            ReleasePreSelectAuraCache();
            return;
        }
        const auto clearTarget = [](ID2D1BitmapRenderTarget* t) {
            RunInkSession(t, [t](ID2D1DeviceContext*, ID2D1SolidColorBrush*) { t->Clear(kTransparent); });
        };
        clearTarget(preSelectMaskTarget_.Get());
        clearTarget(preSelectExpandedTarget_.Get());
        clearTarget(preSelectAuraTarget_.Get());
        // Starting from blank targets: treat every stroke in `next` as newly added.
        added = next;
        removed.clear();
    }

    bool hasDelta = false;
    D2D1_RECT_F deltaBounds{};
    const auto expandDelta = [&](size_t idx) {
        const D2D1_RECT_F rb = CachedBounds(completedStrokes_[idx], dpiScale_);
        deltaBounds = hasDelta ? UnionRect(deltaBounds, rb) : rb;
        hasDelta = true;
    };
    for (const size_t i : added) {
        expandDelta(i);
    }
    for (const size_t i : removed) {
        expandDelta(i);
    }

    const bool dashed = std::any_of(next.begin(), next.end(),
                                    [this](size_t i) { return completedStrokes_[i].dashed; });
    const auto updateMask = [&](ID2D1BitmapRenderTarget* target, float extraRadius) {
        return RunInkSession(target, [&](ID2D1DeviceContext*, ID2D1SolidColorBrush* brush) {
            DrawContext dc;
            dc.factory = factory;
            dc.target = target;
            dc.brush = brush;
            dc.style = EnsureStrokeStyle(factory);
            dc.dashedStyle = dashed ? EnsureDashedStrokeStyle(factory) : nullptr;
            dc.dpiScale = dpiScale_;
            for (const size_t r : removed) {
                const D2D1_RECT_F clearClip =
                    clampToCanvas(Inflate(CachedBounds(completedStrokes_[r], dpiScale_), extraRadius + 1.0f));
                if (clearClip.right > clearClip.left && clearClip.bottom > clearClip.top) {
                    target->PushAxisAlignedClip(clearClip, D2D1_ANTIALIAS_MODE_ALIASED);
                    target->Clear(kTransparent);
                    for (const size_t i : next) {
                        if (RectsIntersect(Inflate(CachedBounds(completedStrokes_[i], dpiScale_), extraRadius + 1.0f),
                                           clearClip)) {
                            DrawStroke(dc, completedStrokes_[i], /*opaqueMask=*/true, extraRadius);
                        }
                    }
                    target->PopAxisAlignedClip();
                }
            }
            for (const size_t i : added) {
                DrawStroke(dc, completedStrokes_[i], /*opaqueMask=*/true, extraRadius);
            }
        });
    };
    const bool maskOk = updateMask(preSelectMaskTarget_.Get(), 0.0f);
    const bool expandedOk = maskOk && updateMask(preSelectExpandedTarget_.Get(), outlinePx);
    ComPtr<ID2D1Bitmap> maskBitmap;
    ComPtr<ID2D1Bitmap> expandedBitmap;
    if (!expandedOk || FAILED(preSelectMaskTarget_->GetBitmap(&maskBitmap)) || !maskBitmap ||
        FAILED(preSelectExpandedTarget_->GetBitmap(&expandedBitmap)) || !expandedBitmap) {
        return;
    }

    const D2D1_RECT_F auraClip = clampToCanvas(Inflate(deltaBounds, pad));
    if (auraClip.right > auraClip.left && auraClip.bottom > auraClip.top) {
        if (!RenderAlphaOutlineFromMasks(preSelectAuraTarget_.Get(), expandedBitmap.Get(), maskBitmap.Get(),
                                         WithAlpha(kSelectionGlow, kPreSelectAuraAlpha), &auraClip) ||
            FAILED(preSelectAuraTarget_->GetBitmap(&preSelectAuraBitmap_))) {
            ReleasePreSelectAuraCache();
            return;
        }
        AddDirty(Inflate(auraClip, kDirtyExtraPad));
    }

    preSelectedIndices_ = std::move(next);
    D2D1_RECT_F unionBounds = CachedBounds(completedStrokes_[preSelectedIndices_.front()], dpiScale_);
    for (size_t k = 1; k < preSelectedIndices_.size(); ++k) {
        unionBounds = UnionRect(unionBounds, CachedBounds(completedStrokes_[preSelectedIndices_[k]], dpiScale_));
    }
    preSelectAuraRect_ = clampToCanvas(Inflate(unionBounds, pad + kDirtyExtraPad));
    preSelectAuraValid_ = preSelectAuraBitmap_ != nullptr;
}

void StrokeEngine::ReleasePreSelectAuraCache() noexcept
{
    preSelectedIndices_.clear();
    lassoPreSelectDirty_ = false;
    preSelectMaskTarget_.Reset();
    preSelectExpandedTarget_.Reset();
    preSelectAuraTarget_.Reset();
    preSelectAuraBitmap_.Reset();
    preSelectAuraRect_ = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    preSelectAuraValid_ = false;
}

void StrokeEngine::DrawSelectionOverlay(ID2D1Factory* factory, ID2D1DeviceContext* context,
                                        ID2D1SolidColorBrush* brush, ID2D1StrokeStyle* roundStyle) const
{
    const float s = dpiScale_;
    const D2D1_POINT_2F offset = DragOffset();

    // The dragged group (move: hidden from the ink layer) or its clones.
    if (ShowsDraggedGroup()) {
        D2D1_MATRIX_3X2_F previous{};
        context->GetTransform(&previous);
        context->SetTransform(D2D1::Matrix3x2F::Translation(offset.x, offset.y) * previous);
        if (dragGroupBitmap_) {
            context->DrawBitmap(dragGroupBitmap_.Get(), &dragGroupRect_, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                                nullptr, nullptr);
        } else {
            const bool dashed = std::any_of(selectedIndices_.begin(), selectedIndices_.end(),
                                            [this](size_t i) { return completedStrokes_[i].dashed; });
            DrawContext dc;
            dc.factory = factory;
            dc.target = context;
            dc.brush = brush;
            dc.style = roundStyle;
            dc.dashedStyle = dashed ? EnsureDashedStrokeStyle(factory) : nullptr;
            dc.dpiScale = s;
            for (const size_t i : selectedIndices_) {
                DrawStroke(dc, completedStrokes_[i]);
            }
        }
        context->SetTransform(previous);
    } else if (ShowsScaledGroup()) {
        if (scaleUseBitmapPreview_ && dragGroupBitmap_) {
            D2D1_MATRIX_3X2_F previous{};
            context->GetTransform(&previous);
            context->SetTransform(D2D1::Matrix3x2F::Scale(scaleSx_, scaleSy_, scaleAnchor_) * previous);
            context->DrawBitmap(dragGroupBitmap_.Get(), &dragGroupRect_, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR,
                                nullptr, nullptr);
            context->SetTransform(previous);
        } else {
            // Live vector preview keeps constant stroke widths (never bitmap-stretched).
            const bool dashed = std::any_of(selectedIndices_.begin(), selectedIndices_.end(),
                                            [this](size_t i) { return completedStrokes_[i].dashed; });
            DrawContext dc;
            dc.factory = factory;
            dc.target = context;
            dc.brush = brush;
            dc.style = roundStyle;
            dc.dashedStyle = dashed ? EnsureDashedStrokeStyle(factory) : nullptr;
            dc.dpiScale = s;
            for (const size_t i : selectedIndices_) {
                const Stroke& stroke = completedStrokes_[i];
                ScaleStrokePoints(stroke.points, scaleAnchor_, scaleSx_, scaleSy_, scaleScratchPts_);
                DrawStroke(dc, stroke, scaleScratchPts_, /*opaqueMask=*/false, /*extraRadius=*/0.0f,
                           /*allowPressure=*/true);
            }
        }
    }

    // Per-stroke aura around selected strokes (same compositing order during
    // drag and after drop: strokes first, knocked-out aura on top). Skip during
    // corner scale because stroke silhouettes change dynamically until drop.
    if (!selectedIndices_.empty() && selectionAuraBitmap_ && !ShowsScaledGroup()) {
        const D2D1_RECT_F dest = OffsetRect(selectionAuraRect_, offset.x, offset.y);
        context->DrawBitmap(selectionAuraBitmap_.Get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                            nullptr, nullptr);
    }

    // Live pre-select aura for strokes currently touched by the active lasso loop.
    if (preSelectAuraValid_ && preSelectAuraBitmap_) {
        const D2D1_RECT_F full =
            D2D1::RectF(0.0f, 0.0f, static_cast<float>(canvasWidth_), static_cast<float>(canvasHeight_));
        context->DrawBitmap(preSelectAuraBitmap_.Get(), &full, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                            nullptr, nullptr);
    }

    // Dashed selection box: subtle tint, phase-locked dashed halo + accent, corner brackets.
    if (!selectedIndices_.empty()) {
        const D2D1_RECT_F box = CurrentSelectionBox();
        const float halfMinSide = std::max(0.0f, std::min(box.right - box.left, box.bottom - box.top) * 0.5f);
        const float radius = std::min(kSelectionBoxRadiusDip * s, halfMinSide);
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(box, radius, radius);
        brush->SetColor(WithAlpha(kSelectionAccent, kSelectionTintAlpha));
        context->FillRoundedRectangle(rr, brush);
        brush->SetColor(kSelectionHalo);
        context->DrawRoundedRectangle(rr, brush, kSelectionHaloDip * s, EnsureSelectionBoxHaloDashStyle(factory));
        brush->SetColor(kSelectionAccent);
        context->DrawRoundedRectangle(rr, brush, kSelectionBorderDip * s, EnsureSelectionBoxDashStyle(factory));

        const float arm = std::max(radius, std::min(kSelectionCornerArmDip * s,
                                                    std::min(box.right - box.left, box.bottom - box.top) * 0.5f));
        // Each bracket follows the rounded border: edge -> corner arc -> edge.
        const auto addBracket = [&](ID2D1GeometrySink* targetSink, D2D1_POINT_2F corner, float ux, float uy) {
            targetSink->BeginFigure(D2D1::Point2F(corner.x + ux * arm, corner.y), D2D1_FIGURE_BEGIN_HOLLOW);
            targetSink->AddLine(D2D1::Point2F(corner.x + ux * radius, corner.y));
            targetSink->AddArc(D2D1::ArcSegment(D2D1::Point2F(corner.x, corner.y + uy * radius),
                                                D2D1::SizeF(radius, radius), 0.0f,
                                                (ux * uy > 0.0f) ? D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE
                                                                 : D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                                D2D1_ARC_SIZE_SMALL));
            targetSink->AddLine(D2D1::Point2F(corner.x, corner.y + uy * arm));
            targetSink->EndFigure(D2D1_FIGURE_END_OPEN);
        };

        ComPtr<ID2D1PathGeometry> corners;
        ComPtr<ID2D1GeometrySink> sink;
        HRESULT hr = factory ? factory->CreatePathGeometry(&corners) : E_POINTER;
        if (SUCCEEDED(hr)) {
            hr = corners->Open(&sink);
        }
        if (SUCCEEDED(hr)) {
            addBracket(sink.Get(), D2D1::Point2F(box.left, box.top), 1.0f, 1.0f);
            addBracket(sink.Get(), D2D1::Point2F(box.right, box.top), -1.0f, 1.0f);
            addBracket(sink.Get(), D2D1::Point2F(box.right, box.bottom), -1.0f, -1.0f);
            addBracket(sink.Get(), D2D1::Point2F(box.left, box.bottom), 1.0f, -1.0f);
            hr = sink->Close();
        }
        if (SUCCEEDED(hr)) {
            brush->SetColor(kSelectionHalo);
            context->DrawGeometry(corners.Get(), brush, (kSelectionCornerWidthDip + 2.0f) * s, roundStyle);
            brush->SetColor(kSelectionGlow);
            context->DrawGeometry(corners.Get(), brush, kSelectionCornerWidthDip * s, roundStyle);
        }

        if (const SelectionHandle activeCorner = ActiveScaleHandle(); activeCorner != SelectionHandle::None && factory) {
            ComPtr<ID2D1PathGeometry> activeGeo;
            ComPtr<ID2D1GeometrySink> activeSink;
            HRESULT activeHr = factory->CreatePathGeometry(&activeGeo);
            if (SUCCEEDED(activeHr)) {
                activeHr = activeGeo->Open(&activeSink);
            }
            if (SUCCEEDED(activeHr)) {
                switch (activeCorner) {
                case SelectionHandle::TopLeft:
                    addBracket(activeSink.Get(), D2D1::Point2F(box.left, box.top), 1.0f, 1.0f);
                    break;
                case SelectionHandle::TopRight:
                    addBracket(activeSink.Get(), D2D1::Point2F(box.right, box.top), -1.0f, 1.0f);
                    break;
                case SelectionHandle::BottomRight:
                    addBracket(activeSink.Get(), D2D1::Point2F(box.right, box.bottom), -1.0f, -1.0f);
                    break;
                case SelectionHandle::BottomLeft:
                    addBracket(activeSink.Get(), D2D1::Point2F(box.left, box.bottom), 1.0f, -1.0f);
                    break;
                case SelectionHandle::None:
                default:
                    break;
                }
                activeHr = activeSink->Close();
            }
            if (SUCCEEDED(activeHr)) {
                brush->SetColor(kLassoCore);
                context->DrawGeometry(activeGeo.Get(), brush, kSelectionCornerWidthDip * s, roundStyle);
            }
        }
    }

    // Lasso loop in progress: translucent fill, haloed white core, accent dashes.
    if (ShowsLassoLoop() && factory) {
        ComPtr<ID2D1PathGeometry> loop;
        ComPtr<ID2D1GeometrySink> sink;
        HRESULT hr = factory->CreatePathGeometry(&loop);
        if (SUCCEEDED(hr)) {
            hr = loop->Open(&sink);
        }
        if (SUCCEEDED(hr)) {
            sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE); // matches LassoPolygon::Contains()
            sink->BeginFigure(lassoPoints_.front(), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLines(lassoPoints_.data() + 1, static_cast<UINT32>(lassoPoints_.size() - 1));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            hr = sink->Close();
        }
        if (FAILED(hr)) {
            DebugLogHr(L"StrokeEngine: lasso geometry", hr);
            return;
        }
        const float line = kLassoLineDip * s;
        brush->SetColor(WithAlpha(kSelectionGlow, kLassoFillAlpha));
        context->FillGeometry(loop.Get(), brush);
        brush->SetColor(kSelectionHalo);
        context->DrawGeometry(loop.Get(), brush, line + 2.0f * s, roundStyle);
        brush->SetColor(kLassoCore);
        context->DrawGeometry(loop.Get(), brush, line, roundStyle);
        brush->SetColor(kSelectionAccent);
        context->DrawGeometry(loop.Get(), brush, line, EnsureSelectionDashStyle(factory));
    }
}

std::vector<Stroke> StrokeEngine::CopySelectedStrokes() const
{
    std::vector<Stroke> copies;
    copies.reserve(selectedIndices_.size());
    for (const size_t i : selectedIndices_) { // ascending: keeps the group's Z-order
        copies.push_back(completedStrokes_[i]);
    }
    return copies;
}

// Appends translated copies on top of the drawing as one undoable step and
// selects them, so they can be dragged right away.
void StrokeEngine::AppendStrokes(std::vector<Stroke> strokes, float dx, float dy)
{
    if (strokes.empty()) {
        return;
    }
    const size_t first = completedStrokes_.size();
    for (Stroke& stroke : strokes) {
        TranslateStroke(stroke, dx, dy, dpiScale_);
        RequestRegionReplay(stroke.bounds);
        completedStrokes_.push_back(std::move(stroke));
    }
    HistoryAction action;
    action.kind = HistoryAction::Kind::AddStrokes;
    action.count = strokes.size();
    PushHistory(std::move(action));

    std::vector<size_t> added(strokes.size());
    for (size_t k = 0; k < added.size(); ++k) {
        added[k] = first + k;
    }
    SetSelection(std::move(added));
}

void StrokeEngine::TranslateStrokes(const std::vector<size_t>& indices, float dx, float dy, bool replayOldBounds)
{
    for (const size_t i : indices) {
        if (i >= completedStrokes_.size()) {
            continue;
        }
        Stroke& stroke = completedStrokes_[i];
        if (replayOldBounds) {
            RequestRegionReplay(CachedBounds(stroke, dpiScale_));
        }
        TranslateStroke(stroke, dx, dy, dpiScale_);
        RequestRegionReplay(stroke.bounds);
    }
}

void StrokeEngine::ApplyTransformedStrokes(const std::vector<TransformedStroke>& items, bool useAfter)
{
    for (const TransformedStroke& item : items) {
        if (item.index >= completedStrokes_.size()) {
            continue;
        }
        Stroke& stroke = completedStrokes_[item.index];
        RequestRegionReplay(CachedBounds(stroke, dpiScale_));
        stroke.points = useAfter ? item.afterPoints : item.beforePoints;
        stroke.bounds = ComputeStrokeBounds(stroke, dpiScale_);
        RequestRegionReplay(stroke.bounds);
    }
}

void StrokeEngine::PushHistory(HistoryAction action)
{
    undoStack_.push_back(std::move(action));
    redoStack_.clear(); // a new edit starts a fresh branch of history
    SyncHistoryFlags();
}

// ============================================================================
// Private helpers
// ============================================================================

bool StrokeEngine::IsStraightLineMode() const noexcept
{
    return drawing_ && shiftHeld_ &&
           (activeStroke_.tool == ToolType::Pen || activeStroke_.tool == ToolType::Highlighter);
}

bool StrokeEngine::IsIncrementalInkStroke() const noexcept
{
    return drawing_ && !wholeStrokeErasing_ &&
           (activeStroke_.tool == ToolType::Eraser || (activeStroke_.tool == ToolType::Pen && !shiftHeld_));
}

bool StrokeEngine::HasUnflushedSegments() const noexcept
{
    const size_t count = activeStroke_.points.size();
    return IsIncrementalInkStroke() && count >= 2 && flushedSegments_ < count - 1;
}

bool StrokeEngine::EraseTouchedStrokes(D2D1_POINT_2F a, D2D1_POINT_2F b)
{
    if (completedStrokes_.empty()) {
        return false;
    }
    const float eraserRadius = std::max(EraserRingRadius(), kWholeEraseMinRadiusDip * dpiScale_);
    bool erasedAny = false;
    for (size_t i = completedStrokes_.size(); i > 0; --i) {
        const size_t idx = i - 1;
        if (HitTestStroke(completedStrokes_[idx], a, b, eraserRadius, dpiScale_)) {
            // Only the erased trace's own area is rebuilt and presented; the
            // rest of the ink layer (and the screen) is untouched.
            RequestRegionReplay(CachedBounds(completedStrokes_[idx], dpiScale_));
            RemovedStroke item;
            item.index = idx;
            item.stroke = std::move(completedStrokes_[idx]);
            completedStrokes_.erase(completedStrokes_.begin() + static_cast<std::ptrdiff_t>(idx));
            activeRemovedStrokes_.push_back(std::move(item));
            erasedAny = true;
        }
    }
    if (erasedAny) {
        SyncHistoryFlags();
    }
    return erasedAny;
}

// Records one freehand sample through the per-stroke capture filter.
//
// The EMA stabilizer state is the last RECORDED point: each new point moves
// emaAlpha_ of the way from it toward the cursor, and is kept only once that
// step reaches minPointSpacing_. Being distance-based rather than per-sample,
// the smoothing feels identical on 125 Hz and 8000 Hz mice, and the lag is
// bounded by minPointSpacing_ / emaAlpha_ (EndStroke closes it exactly).
bool StrokeEngine::AppendFilteredPoint(D2D1_POINT_2F pt, float pressure)
{
    auto& pts = activeStroke_.points;
    if (pts.empty()) {
        pts.push_back(pt);
        if (activeHasPressure_) {
            lastPressure_ = (pressure >= 0.0f) ? std::clamp(pressure, 0.0f, 1.0f) : lastPressure_;
            activeStroke_.pressures.push_back(lastPressure_);
        }
        tentativeValid_ = false;
        return true;
    }
    const D2D1_POINT_2F last = pts.back();
    D2D1_POINT_2F next = pt;
    if (emaAlpha_ < 1.0f) {
        next = D2D1::Point2F(last.x + emaAlpha_ * (pt.x - last.x), last.y + emaAlpha_ * (pt.y - last.y));
    }
    if (activeHasPressure_ && pressure >= 0.0f) {
        const float clampedP = std::clamp(pressure, 0.0f, 1.0f);
        lastPressure_ = lastPressure_ + kPressureEmaAlpha * (clampedP - lastPressure_);
    }
    const float dist = Distance(last, next);
    if (dist < minPointSpacing_) {
        if (activeStroke_.tool != ToolType::Eraser && dist >= kTentativeMinDelta) {
            // Compare against the last dirtied provisional tip so sub-threshold
            // micro-drifts accumulate and eventually dirty, while stationary
            // stylus jitter below kTentativeMinDelta never wakes rendering.
            const bool movedEnough = !tentativeValid_ || Distance(tentativePoint_, next) >= kTentativeMinDelta ||
                                     (activeHasPressure_ &&
                                      std::fabs(tentativePressure_ - lastPressure_) >= kTentativePressureEpsilon);
            if (movedEnough) {
                tentativePoint_ = next;
                tentativePressure_ = lastPressure_;
                tentativeValid_ = true;
            }
        } else {
            tentativeValid_ = false;
        }
        return false; // too close: duplicate from a high-polling-rate mouse or jitter
    }
    tentativeValid_ = false;
    pts.push_back(next);
    if (activeHasPressure_) {
        activeStroke_.pressures.push_back(lastPressure_);
    }
    return true;
}

// Records the exact release point (no stabilizer, no spacing filter), so a
// smoothed stroke always converges onto the cursor and never ends short.
bool StrokeEngine::AppendFinalPoint(D2D1_POINT_2F pt, float pressure)
{
    auto& pts = activeStroke_.points;
    if (!pts.empty() && Distance(pts.back(), pt) < kFinalPointEpsilon) {
        return false;
    }
    pts.push_back(pt);
    if (activeHasPressure_) {
        if (pressure >= 0.0f) {
            const float clampedP = std::clamp(pressure, 0.0f, 1.0f);
            lastPressure_ = lastPressure_ + kPressureEmaAlpha * (clampedP - lastPressure_);
        }
        activeStroke_.pressures.push_back(lastPressure_);
    }
    return true;
}

// Returns true when the active stroke's rendering mode changed.
bool StrokeEngine::ApplyShiftState(bool shiftHeld) noexcept
{
    if (shiftHeld == shiftHeld_) {
        return false;
    }
    const ToolType tool = activeStroke_.tool;
    if (tool == ToolType::Eraser) {
        shiftHeld_ = shiftHeld; // the eraser ignores Shift
        return false;
    }
    if (tool == ToolType::Pen && shiftHeld && flushedSegments_ > 0) {
        // Freehand ink is already baked: rebuild its area without it.
        // Points are kept, so releasing Shift redraws the freehand path.
        RequestRegionReplay(ComputeStrokeBounds(activeStroke_, dpiScale_));
        flushedSegments_ = 0;
    }
    shiftHeld_ = shiftHeld;
    return true;
}

void StrokeEngine::TrackCursorDuringStroke(D2D1_POINT_2F pt)
{
    cursorPos_ = pt;
    cursorVisible_ = pt.x >= 0.0f && pt.y >= 0.0f && pt.x <= static_cast<float>(canvasWidth_) &&
                     pt.y <= static_cast<float>(canvasHeight_);
    RefreshEraserRing();
}

void StrokeEngine::DiscardActiveStroke()
{
    if (selectionDrag_ != SelectionDrag::None) {
        CancelSelectionDrag();
        return;
    }
    if (!drawing_) {
        return;
    }
    if (wholeStrokeErasing_) {
        if (!activeRemovedStrokes_.empty()) {
            for (auto it = activeRemovedStrokes_.rbegin(); it != activeRemovedStrokes_.rend(); ++it) {
                const size_t pos = std::min(it->index, completedStrokes_.size());
                RequestRegionReplay(CachedBounds(it->stroke, dpiScale_));
                completedStrokes_.insert(completedStrokes_.begin() + static_cast<std::ptrdiff_t>(pos),
                                         std::move(it->stroke));
            }
            activeRemovedStrokes_.clear();
        }
        drawing_ = false;
        wholeStrokeErasing_ = false;
        SyncHistoryFlags();
        return;
    }
    if (IsIncrementalInkStroke() && flushedSegments_ > 0) {
        // Remove baked pen ink / restore erased pixels under the stroke only.
        RequestRegionReplay(ComputeStrokeBounds(activeStroke_, dpiScale_));
    }
    if (previewValid_) {
        AddDirty(previewBounds_);
    }
    previewValid_ = false;
    drawing_ = false;
    activeStroke_ = Stroke{};
    shiftHeld_ = false;
    altHeld_ = false;
    flushedSegments_ = 0;
    tentativeValid_ = false;
    RefreshSnapIndicator();
}

void StrokeEngine::SyncHistoryFlags() noexcept
{
    state_.canUndo = !undoStack_.empty();
    state_.canRedo = !redoStack_.empty();
    state_.canClear = !completedStrokes_.empty();
    state_.selectedCount = selectedIndices_.size();
    state_.hasClipboard = !clipboardStrokes_.empty();
}

// Full bounds of what RenderLiveOverlay() draws for the active stroke.
bool StrokeEngine::ComputePreviewBounds(D2D1_RECT_F& bounds) const
{
    if (!drawing_) {
        return false;
    }
    const Stroke& s = activeStroke_;
    if (IsStraightLineMode()) {
        const std::array<D2D1_POINT_2F, 2> line{ startPoint_, currentPoint_ };
        bounds = StrokeBounds(s.tool, s.width, dpiScale_, line);
        return true;
    }
    if (IsShapeTool(s.tool)) {
        const std::array<D2D1_POINT_2F, 2> shape{ startPoint_, ResolveActiveShapeEnd() };
        bounds = StrokeBounds(s.tool, s.width, dpiScale_, shape);
        return true;
    }
    if (s.points.empty()) {
        return false;
    }
    if (s.tool == ToolType::Highlighter) {
        const float pad = StrokePad(EffectiveMaxWidth(s.width, !s.pressures.empty()));
        bounds = StrokeBounds(s.tool, EffectiveMaxWidth(s.width, !s.pressures.empty()), dpiScale_, s.points);
        if (tentativeValid_) {
            bounds = UnionRect(bounds, PadPoint(tentativePoint_, pad));
        }
        return true;
    }
    if (s.tool == ToolType::Pen) {
        const size_t n = s.points.size() - 1;
        const float pad = StrokePad(EffectiveMaxWidth(s.width, !s.pressures.empty()));
        bounds = PointsBounds(s.points, (n == 0) ? 0 : n - 1, n, pad);
        if (tentativeValid_) {
            bounds = UnionRect(bounds, PadPoint(tentativePoint_, pad));
        }
        return true;
    }
    return false; // Eraser: drawn straight into the ink layer
}

void StrokeEngine::RefreshPreview(bool incrementalHighlighter, const D2D1_POINT_2F* previousTentative)
{
    const auto& pts = activeStroke_.points;
    if (incrementalHighlighter && previewValid_ && pts.size() >= 2) {
        // Appending P[n] changes the old tail (including any prior provisional
        // tip) and adds a segment + new tail, all inside the hull of P[n-2..n]
        // plus `previousTentative`.
        const size_t n = pts.size() - 1;
        const float pad = StrokePad(EffectiveMaxWidth(activeStroke_.width, activeHasPressure_));
        D2D1_RECT_F local = PointsBounds(pts, (n >= 2) ? n - 2 : 0, n, pad);
        if (previousTentative != nullptr) {
            local = UnionRect(local, PadPoint(*previousTentative, pad));
        }
        AddDirty(local);
        previewBounds_ = UnionRect(previewBounds_, local);
        return;
    }

    D2D1_RECT_F next{};
    const bool hasNext = ComputePreviewBounds(next);
    if (previewValid_) {
        AddDirty(previewBounds_);
    }
    if (hasNext) {
        AddDirty(next);
    }
    previewBounds_ = next;
    previewValid_ = hasNext;
}

void StrokeEngine::RefreshHighlighterTentative(bool prevValid, D2D1_POINT_2F prevPt)
{
    const auto& pts = activeStroke_.points;
    if (!previewValid_ || pts.empty()) {
        RefreshPreview(false);
        return;
    }
    // Only the final segment + provisional tip changed: dirty the hull of
    // {P[n-1], P[n], old tip, new tip} without invalidating the whole stroke.
    const size_t n = pts.size() - 1;
    const float pad = StrokePad(EffectiveMaxWidth(activeStroke_.width, activeHasPressure_));
    D2D1_RECT_F local = PointsBounds(pts, (n == 0) ? 0 : n - 1, n, pad);
    if (prevValid) {
        local = UnionRect(local, PadPoint(prevPt, pad));
    }
    if (tentativeValid_) {
        local = UnionRect(local, PadPoint(tentativePoint_, pad));
    }
    AddDirty(local);
    previewBounds_ = UnionRect(previewBounds_, local);
}

void StrokeEngine::RefreshEraserRing()
{
    const bool show = state_.tool == ToolType::Eraser && cursorVisible_ && !hardwareEraserRing_;
    D2D1_RECT_F next{};
    if (show) {
        const float r = EraserRingRadius() + kRingPad;
        next =D2D1::RectF(cursorPos_.x - r, cursorPos_.y - r, cursorPos_.x + r, cursorPos_.y + r);
        if (ringValid_ && RectEquals(next, ringBounds_)) {
            return;
        }
    }
    if (ringValid_) {
        AddDirty(ringBounds_); // erase the previous ring (no ghosts)
    }
    if (show) {
        AddDirty(next);
    }
    ringBounds_ = next;
    ringValid_ = show;
}

float StrokeEngine::EraserRingRadius() const noexcept
{
    return std::max(GetStrokeWidthPx(ToolType::Eraser, state_.size, dpiScale_, config_) * 0.5f, kRingMinRadius);
}

bool StrokeEngine::FindSnapTarget(D2D1_POINT_2F pt, D2D1_POINT_2F& outTarget,
                                  const D2D1_POINT_2F* excludePoint,
                                  SnapKind* outKind) const noexcept
{
    if (outKind != nullptr) {
        *outKind = SnapKind::None;
    }
    if (!config_.shapeSnapEnabled || completedStrokes_.empty()) {
        return false;
    }
    const float radius = config_.shapeSnapRadiusDip * SanitizeScale(dpiScale_);
    const float radiusSq = radius * radius;

    // Two-tier snap priority: discrete anchors (endpoints, corners, midpoints,
    // cardinals) always beat continuous edges so the cursor locks cleanly onto
    // exact vertices and halfway marks before sliding along an outline.
    float bestAnchorDistSq = radiusSq + 1.0f;
    D2D1_POINT_2F bestAnchor{};
    SnapKind bestAnchorKind = SnapKind::None;
    bool foundAnchor = false;

    float bestEdgeDistSq = radiusSq + 1.0f;
    D2D1_POINT_2F bestEdge{};
    bool foundEdge = false;

    const auto isExcluded = [excludePoint](D2D1_POINT_2F candidate) noexcept {
        return excludePoint != nullptr &&
               std::fabs(candidate.x - excludePoint->x) < kSnapSelfExcludeEps &&
               std::fabs(candidate.y - excludePoint->y) < kSnapSelfExcludeEps;
    };

    std::array<ShapeSnapAnchor, 8> anchors{};
    for (size_t i = completedStrokes_.size(); i > 0; --i) {
        const Stroke& s = completedStrokes_[i - 1];
        if (!IsShapeTool(s.tool)) {
            continue;
        }
        const D2D1_RECT_F b = CachedBounds(s, dpiScale_);
        if (pt.x < b.left - radius || pt.x > b.right + radius ||
            pt.y < b.top - radius || pt.y > b.bottom + radius) {
            continue;
        }
        const size_t count = CollectShapeSnapAnchors(s, anchors);
        for (size_t k = 0; k < count; ++k) {
            const ShapeSnapAnchor& anchor = anchors[k];
            if (isExcluded(anchor.pt)) {
                continue;
            }
            const float dx = anchor.pt.x - pt.x;
            const float dy = anchor.pt.y - pt.y;
            const float distSq = dx * dx + dy * dy;
            if (distSq <= radiusSq && distSq < bestAnchorDistSq) {
                bestAnchorDistSq = distSq;
                bestAnchor = anchor.pt;
                bestAnchorKind = anchor.kind;
                foundAnchor = true;
            }
        }
        if (!foundAnchor) {
            D2D1_POINT_2F edgePt{};
            if (ClosestPointOnShapeEdge(s, pt, edgePt) && !isExcluded(edgePt)) {
                const float dx = edgePt.x - pt.x;
                const float dy = edgePt.y - pt.y;
                const float distSq = dx * dx + dy * dy;
                if (distSq <= radiusSq && distSq < bestEdgeDistSq) {
                    bestEdgeDistSq = distSq;
                    bestEdge = edgePt;
                    foundEdge = true;
                }
            }
        }
    }

    if (foundAnchor) {
        outTarget = bestAnchor;
        if (outKind != nullptr) {
            *outKind = bestAnchorKind;
        }
        return true;
    }
    if (foundEdge) {
        outTarget = bestEdge;
        if (outKind != nullptr) {
            *outKind = SnapKind::Edge;
        }
        return true;
    }
    return false;
}

D2D1_POINT_2F StrokeEngine::ResolveActiveShapeEnd(SnapKind* outKind) const noexcept
{
    if (outKind != nullptr) {
        *outKind = SnapKind::None;
    }
    if (!shiftHeld_ && !altHeld_) {
        D2D1_POINT_2F target{};
        SnapKind kind = SnapKind::None;
        if (FindSnapTarget(currentPoint_, target, &startPoint_, &kind)) {
            if (outKind != nullptr) {
                *outKind = kind;
            }
            return target;
        }
    }
    return ResolveShapeEnd(activeStroke_.tool, startPoint_, currentPoint_, shiftHeld_);
}

void StrokeEngine::RefreshSnapIndicator()
{
    bool show = false;
    D2D1_POINT_2F pos{};
    SnapKind kind = SnapKind::None;
    if (drawing_) {
        if (IsShapeTool(activeStroke_.tool)) {
            const D2D1_POINT_2F resolved = ResolveActiveShapeEnd(&kind);
            if (kind != SnapKind::None) {
                show = true;
                pos = resolved;
            }
        }
    } else if (cursorVisible_ && IsShapeTool(state_.tool) && !hoverAltHeld_) {
        if (FindSnapTarget(cursorPos_, pos, nullptr, &kind)) {
            show = true;
        }
    }

    D2D1_RECT_F next{};
    if (show) {
        const float s = SanitizeScale(dpiScale_);
        const float glyphRadius = (kind == SnapKind::Midpoint) ? kSnapIndicatorMidpointRadiusDip
                                  : (kind == SnapKind::Edge)   ? kSnapIndicatorEdgeRadiusDip
                                                               : kSnapIndicatorRadiusDip;
        const float r = (glyphRadius + kSnapIndicatorHaloWidthDip * 0.5f) * s + kDirtyExtraPad;
        next = D2D1::RectF(pos.x - r, pos.y - r, pos.x + r, pos.y + r);
        if (snapIndicatorValid_ && snapIndicatorVisible_ && snapIndicatorKind_ == kind &&
            RectEquals(next, snapIndicatorBounds_)) {
            snapIndicatorPos_ = pos;
            return;
        }
    }
    if (snapIndicatorValid_) {
        AddDirty(snapIndicatorBounds_);
    }
    if (show) {
        AddDirty(next);
    }
    snapIndicatorPos_ = pos;
    snapIndicatorKind_ = show ? kind : SnapKind::None;
    snapIndicatorVisible_ = show;
    snapIndicatorBounds_ = next;
    snapIndicatorValid_ = show;
}

void StrokeEngine::DrawSnapIndicator(ID2D1DeviceContext* context, ID2D1SolidColorBrush* brush,
                                     ID2D1StrokeStyle* roundStyle) const
{
    const float s = SanitizeScale(dpiScale_);
    if (snapIndicatorKind_ == SnapKind::Midpoint) {
        // Diamond glyph for halfway (midpoint) anchors.
        const float r = kSnapIndicatorMidpointRadiusDip * s;
        const std::array<D2D1_POINT_2F, 4> v{
            D2D1::Point2F(snapIndicatorPos_.x, snapIndicatorPos_.y - r),
            D2D1::Point2F(snapIndicatorPos_.x + r, snapIndicatorPos_.y),
            D2D1::Point2F(snapIndicatorPos_.x, snapIndicatorPos_.y + r),
            D2D1::Point2F(snapIndicatorPos_.x - r, snapIndicatorPos_.y),
        };
        brush->SetColor(kSnapIndicatorHaloColor);
        for (size_t i = 0; i < 4; ++i) {
            context->DrawLine(v[i], v[(i + 1) % 4], brush, kSnapIndicatorHaloWidthDip * s, roundStyle);
        }
        brush->SetColor(kSnapIndicatorRingColor);
        for (size_t i = 0; i < 4; ++i) {
            context->DrawLine(v[i], v[(i + 1) % 4], brush, kSnapIndicatorRingWidthDip * s, roundStyle);
        }
        const float dotR = kSnapIndicatorDotDip * s;
        brush->SetColor(kSnapIndicatorDotColor);
        context->FillEllipse(D2D1::Ellipse(snapIndicatorPos_, dotR, dotR), brush);
        return;
    }

    const float r = (snapIndicatorKind_ == SnapKind::Edge ? kSnapIndicatorEdgeRadiusDip : kSnapIndicatorRadiusDip) * s;
    const D2D1_ELLIPSE ring = D2D1::Ellipse(snapIndicatorPos_, r, r);
    brush->SetColor(kSnapIndicatorHaloColor);
    context->DrawEllipse(ring, brush, kSnapIndicatorHaloWidthDip * s);
    brush->SetColor(kSnapIndicatorRingColor);
    context->DrawEllipse(ring, brush, kSnapIndicatorRingWidthDip * s);
    if (snapIndicatorKind_ != SnapKind::Edge) {
        const float dotR = kSnapIndicatorDotDip * s;
        brush->SetColor(kSnapIndicatorDotColor);
        context->FillEllipse(D2D1::Ellipse(snapIndicatorPos_, dotR, dotR), brush);
    }
}

D2D1_RECT_F StrokeEngine::VirtualCursorBounds() const noexcept
{
    if (state_.tool == ToolType::Eraser) {
        const float r = EraserDotRadius(dpiScale_) + kVirtualCursorPad;
        return D2D1::RectF(std::floor(virtualCursorPos_.x - r), std::floor(virtualCursorPos_.y - r),
                           std::ceil(virtualCursorPos_.x + r), std::ceil(virtualCursorPos_.y + r));
    }
    return ComputeCrosshairLayout(virtualCursorPos_, dpiScale_).bounds;
}

// Same pattern as the eraser ring: dirty the old bounds and the new ones, so
// the software cursor glides with the ink and never leaves a ghost.
void StrokeEngine::RefreshVirtualCursor()
{
    const bool show = virtualCursorVisible_;
    D2D1_RECT_F next{};
    if (show) {
        next = VirtualCursorBounds();
        if (virtualCursorValid_ && RectEquals(next, virtualCursorBounds_)) {
            return;
        }
    }
    if (virtualCursorValid_) {
        AddDirty(virtualCursorBounds_);
    }
    if (show) {
        AddDirty(next);
    }
    virtualCursorBounds_ = next;
    virtualCursorValid_ = show;
}

void StrokeEngine::AddDirty(const D2D1_RECT_F& rect) noexcept
{
    if (IsRectEmpty(rect)) {
        return;
    }
    pendingDirtyRect_ = hasPendingDirty_ ? UnionRect(pendingDirtyRect_, rect) : rect;
    hasPendingDirty_ = true;
}

// Schedules a rebuild of `region` on the next flush (or the synchronous replay
// in Undo / Redo). Regions accumulate until consumed.
void StrokeEngine::RequestRegionReplay(const D2D1_RECT_F& region, bool invalidatesInkSync)
{
    if (invalidatesInkSync) {
        inkTargetSynced_ = false;
    }
    if (IsRectEmpty(region)) {
        return;
    }
    if (!pendingCommits_.empty()) {
        // Undrawn commits are tracked by index, which an erase / undo may shift:
        // rebuild everything instead (rare: same-frame commit + erase / undo).
        needsReplay_ = true;
        pendingFullRedraw_ = true;
    }
    if (needsReplay_) {
        return; // a full replay already covers every region
    }
    pendingReplayRegion_ = hasReplayRegion_ ? UnionRect(pendingReplayRegion_, region) : region;
    hasReplayRegion_ = true;
}

// Clears the ink layer to transparent and replays the whole vector history
// (plus any baked part of the active Pen/Eraser stroke) in a single pass.
bool StrokeEngine::ReplayAll(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget)
{
    const bool ok = ReplayStrokes(factory, inkTarget, nullptr);
    pendingFullRedraw_ = true;
    if (!ok) {
        needsReplay_ = true;
        return false;
    }
    needsReplay_ = false;
    hasReplayRegion_ = false;
    pendingCommits_.clear();
    return true;
}

bool StrokeEngine::ReplayRegion(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget)
{
    if (!hasReplayRegion_) {
        return true;
    }
    hasReplayRegion_ = false;

    // Whole pixels only, so the clear and the redraw cover the same pixel set
    // under the aliased clip (no half-cleared anti-aliased seams at the edge).
    const float w = static_cast<float>(canvasWidth_);
    const float h = static_cast<float>(canvasHeight_);
    const D2D1_RECT_F region = D2D1::RectF(std::clamp(std::floor(pendingReplayRegion_.left), 0.0f, w),
                                           std::clamp(std::floor(pendingReplayRegion_.top), 0.0f, h),
                                           std::clamp(std::ceil(pendingReplayRegion_.right), 0.0f, w),
                                           std::clamp(std::ceil(pendingReplayRegion_.bottom), 0.0f, h));
    if (IsRectEmpty(region)) {
        return true; // entirely off-canvas: nothing visible changed
    }

    if (!ReplayStrokes(factory, inkTarget, &region)) {
        needsReplay_ = true; // ink layer state unknown: rebuild it all next frame
        pendingFullRedraw_ = true;
        return false;
    }
    AddDirty(region);
    return true;
}

// Shared replay pass. With a region, only that area is cleared (the clip also
// bounds Clear) and only strokes whose cached bounds reach it are redrawn.
bool StrokeEngine::ReplayStrokes(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget,
                                 const D2D1_RECT_F* region)
{
    ComPtr<ID2D1Factory> factoryHolder;
    ID2D1Factory* baseFactory = ResolveFactory(factory, inkTarget, factoryHolder);
    ID2D1StrokeStyle* style = EnsureStrokeStyle(baseFactory);
    ID2D1StrokeStyle* dashedStyle = AnyDashed(completedStrokes_) ? EnsureDashedStrokeStyle(baseFactory) : nullptr;

    const bool fullReplay = region == nullptr;
    size_t replayedSegments = flushedSegments_;
    const bool ok = RunInkSession(inkTarget, [&](ID2D1DeviceContext* inkCtx, ID2D1SolidColorBrush* brush) {
        if (!fullReplay) {
            inkTarget->PushAxisAlignedClip(*region, D2D1_ANTIALIAS_MODE_ALIASED);
        }
        inkTarget->Clear(kTransparent);

        DrawContext dc;
        dc.factory = baseFactory;
        dc.target = inkTarget;
        dc.brush = brush;
        dc.style = style;
        dc.dashedStyle = dashedStyle;
        dc.dpiScale = dpiScale_;

        // Each stroke replays with its own stored style, never the current config.
        // A selection being dragged is drawn by the live overlay instead.
        size_t hidden = 0; // walks the ascending selectedIndices_
        for (size_t i = 0; i < completedStrokes_.size(); ++i) {
            if (selectionHidden_) {
                while (hidden < selectedIndices_.size() && selectedIndices_[hidden] < i) {
                    ++hidden;
                }
                if (hidden < selectedIndices_.size() && selectedIndices_[hidden] == i) {
                    continue;
                }
            }
            const Stroke& s = completedStrokes_[i];
            if (!fullReplay && !RectsIntersect(CachedBounds(s, dpiScale_), *region)) {
                continue;
            }
            WithToolBlend(s.tool, inkCtx, [&] { DrawStroke(dc, s); });
        }

        // The active Pen / pixel-Eraser stroke. A full replay bakes every
        // recorded segment; a region replay restores only what was already
        // baked, because segments drawn inside the clip alone would be
        // skipped outside it by the next incremental flush.
        if (IsIncrementalInkStroke() && activeStroke_.points.size() >= 2) {
            const Stroke& a = activeStroke_;
            const size_t n = a.points.size() - 1;
            const size_t upTo = fullReplay ? n : std::min(flushedSegments_, n);
            if (upTo > 0) {
                brush->SetColor(a.color);
                WithToolBlend(a.tool, inkCtx, [&] {
                    DrawPressureSegments(dc, a.width, a.smoothed, a.points, a.pressures, 0, upTo, false);
                });
            }
            replayedSegments = upTo;
        } else if (fullReplay) {
            replayedSegments = 0;
        }

        if (!fullReplay) {
            inkTarget->PopAxisAlignedClip();
        }
    });

    if (ok) {
        flushedSegments_ = replayedSegments;
    }
    return ok;
}

// Draws just-completed strokes and newly completed active segments onto the
// ink layer, accumulating only their padded bounds as dirty.
bool StrokeEngine::DrawPendingInk(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget)
{
    ComPtr<ID2D1Factory> factoryHolder;
    ID2D1Factory* baseFactory = ResolveFactory(factory, inkTarget, factoryHolder);
    ID2D1StrokeStyle* style = EnsureStrokeStyle(baseFactory);
    const bool needsDash = std::any_of(pendingCommits_.begin(), pendingCommits_.end(), [this](const PendingCommit& pc) {
        return pc.strokeIndex < completedStrokes_.size() && completedStrokes_[pc.strokeIndex].dashed;
    });
    ID2D1StrokeStyle* dashedStyle = needsDash ? EnsureDashedStrokeStyle(baseFactory) : nullptr;

    const bool ok = RunInkSession(inkTarget, [&](ID2D1DeviceContext* inkCtx, ID2D1SolidColorBrush* brush) {
        DrawContext dc;
        dc.factory = baseFactory;
        dc.target = inkTarget;
        dc.brush = brush;
        dc.style = style;
        dc.dashedStyle = dashedStyle;
        dc.dpiScale = dpiScale_;

        // Completed strokes first: they are older than the active stroke.
        for (const PendingCommit& pc : pendingCommits_) {
            if (pc.strokeIndex >= completedStrokes_.size()) {
                continue;
            }
            const Stroke& s = completedStrokes_[pc.strokeIndex];
            const float maxW = EffectiveMaxWidth(s.width, !s.pressures.empty());
            if (pc.drawnSegments > 0 && s.points.size() >= 2) {
                // Incremental Pen/Eraser: only the remaining segments + tail.
                const size_t n = s.points.size() - 1;
                brush->SetColor(s.color);
                WithToolBlend(s.tool, inkCtx, [&] {
                    DrawPressureSegments(dc, s.width, s.smoothed, s.points, s.pressures, pc.drawnSegments, n, true);
                });
                AddDirty(SegmentBounds(s.points, pc.drawnSegments, n, true, StrokePad(maxW)));
            } else {
                WithToolBlend(s.tool, inkCtx, [&] { DrawStroke(dc, s); });
                AddDirty(StrokeBounds(s.tool, maxW, dpiScale_, s.points));
            }
        }

        if (HasUnflushedSegments()) {
            const Stroke& a = activeStroke_;
            const size_t n = a.points.size() - 1;
            const float maxW = EffectiveMaxWidth(a.width, !a.pressures.empty());
            brush->SetColor(a.color);
            WithToolBlend(a.tool, inkCtx, [&] {
                DrawPressureSegments(dc, a.width, a.smoothed, a.points, a.pressures, flushedSegments_, n, false);
            });
            AddDirty(SegmentBounds(a.points, flushedSegments_, n, false, StrokePad(maxW)));
            flushedSegments_ = n;
        }
    });

    pendingCommits_.clear();
    if (!ok) {
        // Ink layer state is unknown: rebuild it from the vectors next frame.
        needsReplay_ = true;
        pendingFullRedraw_ = true;
    }
    return ok;
}

ID2D1StrokeStyle* StrokeEngine::EnsureStrokeStyle(ID2D1Factory* factory) const
{
    if (factory == nullptr) {
        return nullptr;
    }
    if (strokeStyle_ && styleFactory_.Get() == factory) {
        return strokeStyle_.Get();
    }

    strokeStyle_.Reset();
    styleFactory_.Reset();

    const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND, 10.0f,
        D2D1_DASH_STYLE_SOLID, 0.0f);
    const HRESULT hr = factory->CreateStrokeStyle(props, nullptr, 0, &strokeStyle_);
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: CreateStrokeStyle", hr);
        strokeStyle_.Reset();
        return nullptr;
    }
    styleFactory_ = factory;
    return strokeStyle_.Get();
}

// Lazily created dashed style for Line / Arrow shaft / Rectangle / Ellipse
// outlines. Dash lengths are in stroke widths, so dashes scale with the brush.
// Rebuilt whenever the factory changes; released in ClearDeviceResources().
ID2D1StrokeStyle* StrokeEngine::EnsureDashedStrokeStyle(ID2D1Factory* factory) const
{
    if (factory == nullptr) {
        return nullptr;
    }
    if (dashedStrokeStyle_ && dashFactory_.Get() == factory) {
        return dashedStrokeStyle_.Get();
    }

    dashedStrokeStyle_.Reset();
    dashFactory_.Reset();

    const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND, 10.0f,
        D2D1_DASH_STYLE_CUSTOM, 0.0f);
    const HRESULT hr = factory->CreateStrokeStyle(props, kDashPattern.data(),
                                                  static_cast<UINT32>(kDashPattern.size()), &dashedStrokeStyle_);
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: CreateStrokeStyle (dashed)", hr);
        dashedStrokeStyle_.Reset();
        return nullptr; // DrawContext::LineStyle() falls back to the solid style
    }
    dashFactory_ = factory;
    return dashedStrokeStyle_.Get();
}

// Flat-capped "marching ants" dashes for the lasso loop (in line widths).
ID2D1StrokeStyle* StrokeEngine::EnsureSelectionDashStyle(ID2D1Factory* factory) const
{
    if (factory == nullptr) {
        return nullptr;
    }
    if (selectionDashStyle_ && selectionDashFactory_.Get() == factory) {
        return selectionDashStyle_.Get();
    }
    selectionDashStyle_.Reset();
    selectionDashFactory_.Reset();

    const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_ROUND, 10.0f,
        D2D1_DASH_STYLE_CUSTOM, 0.0f);
    const HRESULT hr = factory->CreateStrokeStyle(props, kSelectionDashPattern.data(),
                                                  static_cast<UINT32>(kSelectionDashPattern.size()),
                                                  &selectionDashStyle_);
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: CreateStrokeStyle (selection)", hr);
        selectionDashStyle_.Reset();
        return nullptr; // the loop then shows only its solid core
    }
    selectionDashFactory_ = factory;
    return selectionDashStyle_.Get();
}

// Round-capped dashes for the selection box border (in border widths).
ID2D1StrokeStyle* StrokeEngine::EnsureSelectionBoxDashStyle(ID2D1Factory* factory) const
{
    if (factory == nullptr) {
        return nullptr;
    }
    if (selectionBoxDashStyle_ && selectionBoxDashFactory_.Get() == factory) {
        return selectionBoxDashStyle_.Get();
    }
    selectionBoxDashStyle_.Reset();
    selectionBoxHaloDashStyle_.Reset();
    selectionBoxDashFactory_.Reset();

    const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND, 10.0f,
        D2D1_DASH_STYLE_CUSTOM, 0.0f);
    HRESULT hr = factory->CreateStrokeStyle(props, kSelectionBoxDashPattern.data(),
                                            static_cast<UINT32>(kSelectionBoxDashPattern.size()),
                                            &selectionBoxDashStyle_);
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: CreateStrokeStyle (selection box dash)", hr);
        selectionBoxDashStyle_.Reset();
        return nullptr;
    }
    hr = factory->CreateStrokeStyle(props, kSelectionBoxHaloDashPattern.data(),
                                    static_cast<UINT32>(kSelectionBoxHaloDashPattern.size()),
                                    &selectionBoxHaloDashStyle_);
    if (FAILED(hr)) {
        DebugLogHr(L"StrokeEngine: CreateStrokeStyle (selection box halo dash)", hr);
        selectionBoxHaloDashStyle_.Reset();
    }
    selectionBoxDashFactory_ = factory;
    return selectionBoxDashStyle_.Get();
}

// Phase-locked contrast halo for the dashed selection box border.
ID2D1StrokeStyle* StrokeEngine::EnsureSelectionBoxHaloDashStyle(ID2D1Factory* factory) const
{
    EnsureSelectionBoxDashStyle(factory);
    return selectionBoxHaloDashStyle_.Get();
}

} // namespace wind
