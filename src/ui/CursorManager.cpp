#include "CursorManager.h"

#include "../core/ComUtil.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace wind {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 2.0f * kPi;

// Matches StrokeEngine's eraser ring geometry & colors so hardware and software
// rings look visually identical.
constexpr float kRingHaloWidth = 3.5f;
constexpr float kRingInnerWidth = 1.5f;
constexpr float kRingMinRadius = 2.0f;
constexpr float kEraserDotRadiusDip = 3.0f;
constexpr float kEraserDotCoreRatio = 0.6f;

struct Rgba {
    float r;
    float g;
    float b;
    float a;
};

constexpr Rgba kRingHaloColor{ 0.0f, 0.0f, 0.0f, 0.55f };
constexpr Rgba kRingInnerColor{ 1.0f, 1.0f, 1.0f, 0.95f };
constexpr Rgba kWholeRingHaloColor{ 1.00f, 0.27f, 0.23f, 0.55f };
constexpr Rgba kWholeRingInnerColor{ 1.00f, 0.92f, 0.91f, 0.96f };
constexpr Rgba kDotRimColor{ 0.0f, 0.0f, 0.0f, 0.92f };
constexpr Rgba kDotCoreColor{ 1.0f, 1.0f, 1.0f, 1.0f };

// Premultiplied Porter-Duff "src over dst".
struct PremulRgba {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 0.0f;
};

void CompositeOver(PremulRgba& dst, Rgba src, float coverage) noexcept {
    const float sa = std::clamp(src.a * coverage, 0.0f, 1.0f);
    if (sa <= 0.0f) {
        return;
    }
    const float inv = 1.0f - sa;
    dst.r = src.r * sa + dst.r * inv;
    dst.g = src.g * sa + dst.g * inv;
    dst.b = src.b * sa + dst.b * inv;
    dst.a = sa + dst.a * inv;
}

float SmoothCoverage(float signedDist) noexcept {
    // 1.0 inside (signedDist <= -0.5), 0.0 outside (signedDist >= +0.5).
    return std::clamp(0.5f - signedDist, 0.0f, 1.0f);
}

// Antialiased dash coverage along a circle of radius `r`, mirroring D2D's
// D2D1_DASH_STYLE_DASH feel with crisp, evenly-spaced dashes.
float CircleDashCoverage(float angleRad, float radiusPx) noexcept {
    const float circumference = kTwoPi * std::max(radiusPx, 1.0f);
    // Target ~9 px per dash+gap cycle, snapped to an even integer dash count.
    const int dashCount = std::max(6, static_cast<int>(std::lround(circumference / 9.5f)));
    const float cycleArc = circumference / static_cast<float>(dashCount);
    const float dashArc = cycleArc * 0.58f;

    float normAngle = std::fmod(angleRad, kTwoPi);
    if (normAngle < 0.0f) {
        normAngle += kTwoPi;
    }
    const float posAlongCircle = normAngle * std::max(radiusPx, 1.0f);
    const float phase = std::fmod(posAlongCircle, cycleArc);

    // Signed distance to the dash segment [0, dashArc] wrapped on [0, cycleArc].
    const float dStart = std::min(phase, cycleArc - phase);
    const float dEnd = std::fabs(phase - dashArc);
    if (phase <= dashArc) {
        // Inside dash: soft edge within 0.6 px of ends.
        const float edgeDist = std::min(phase, dashArc - phase);
        return std::clamp(edgeDist + 0.5f, 0.0f, 1.0f);
    }
    const float outsideDist = std::min(dEnd, dStart);
    return std::clamp(0.5f - outsideDist, 0.0f, 1.0f);
}

uint32_t PackPremulBgra(const PremulRgba& p) noexcept {
    const float a = std::clamp(p.a, 0.0f, 1.0f);
    const auto ba = static_cast<uint32_t>(std::lround(a * 255.0f));
    const auto br = static_cast<uint32_t>(std::lround(std::clamp(p.r, 0.0f, a) * 255.0f));
    const auto bg = static_cast<uint32_t>(std::lround(std::clamp(p.g, 0.0f, a) * 255.0f));
    const auto bb = static_cast<uint32_t>(std::lround(std::clamp(p.b, 0.0f, a) * 255.0f));
    return (ba << 24) | (br << 16) | (bg << 8) | bb;
}

} // namespace

CursorManager::~CursorManager() {
    Reset();
}

HCURSOR CursorManager::Arrow() {
    static const HCURSOR cached = LoadCursorW(nullptr, IDC_ARROW);
    return cached;
}

HCURSOR CursorManager::Hand() {
    static const HCURSOR cached = LoadCursorW(nullptr, IDC_HAND);
    return cached ? cached : Arrow();
}

HCURSOR CursorManager::IBeam() {
    static const HCURSOR cached = LoadCursorW(nullptr, IDC_IBEAM);
    return cached ? cached : Arrow();
}

HCURSOR CursorManager::Move() {
    static const HCURSOR cached = LoadCursorW(nullptr, IDC_SIZEALL);
    return cached ? cached : Arrow();
}

HCURSOR CursorManager::SizeNWSE() {
    static const HCURSOR cached = LoadCursorW(nullptr, IDC_SIZENWSE);
    return cached ? cached : Arrow();
}

HCURSOR CursorManager::SizeNESW() {
    static const HCURSOR cached = LoadCursorW(nullptr, IDC_SIZENESW);
    return cached ? cached : Arrow();
}

HCURSOR CursorManager::Cross() {
    static const HCURSOR cached = LoadCursorW(nullptr, IDC_CROSS);
    return cached ? cached : Arrow();
}

HCURSOR CursorManager::NativePen() {
    static const HCURSOR cached = []() -> HCURSOR {
        // OCR_PEN (32631): native Windows pen cursor (e.g. aero_pen.cur),
        // respecting the user's Windows cursor scheme and DPI scaling.
        auto* pen = static_cast<HCURSOR>(
            LoadImageW(nullptr, MAKEINTRESOURCEW(32631), IMAGE_CURSOR, 0, 0, LR_SHARED));
        return pen ? pen : Arrow();
    }();
    return cached;
}

bool CursorManager::IsPenOrTouchMouseMessage() noexcept {
    constexpr DWORD kSignatureMask = 0xFFFFFF00u;
    constexpr DWORD kPenOrTouchSignature = 0xFF515700u;
    return (static_cast<DWORD>(GetMessageExtraInfo()) & kSignatureMask) == kPenOrTouchSignature;
}

bool CursorManager::IsPenMouseMessage() noexcept {
    constexpr DWORD kPenMask = 0xFFFFFF80u;
    constexpr DWORD kPenSignature = 0xFF515700u;
    return (static_cast<DWORD>(GetMessageExtraInfo()) & kPenMask) == kPenSignature;
}

void CursorManager::DisableWindowsInkFeedback(HWND hwnd) noexcept {
    if (!hwnd) {
        return;
    }
    constexpr FEEDBACK_TYPE kFeedbacks[] = {
        FEEDBACK_PEN_BARRELVISUALIZATION,
        FEEDBACK_PEN_TAP,
        FEEDBACK_PEN_DOUBLETAP,
        FEEDBACK_PEN_PRESSANDHOLD,
        FEEDBACK_PEN_RIGHTTAP,
        FEEDBACK_TOUCH_CONTACTVISUALIZATION,
        FEEDBACK_TOUCH_TAP,
        FEEDBACK_TOUCH_DOUBLETAP,
        FEEDBACK_TOUCH_PRESSANDHOLD,
        FEEDBACK_TOUCH_RIGHTTAP,
    };
    BOOL enabled = FALSE;
    for (const FEEDBACK_TYPE fb : kFeedbacks) {
        SetWindowFeedbackSetting(hwnd, fb, 0, sizeof(enabled), &enabled);
    }
}

bool CursorManager::IsPenBarrelDown(const POINTER_PEN_INFO& penInfo) noexcept {
    return (penInfo.penFlags & PEN_FLAG_BARREL) != 0 ||
           (penInfo.pointerInfo.pointerFlags & POINTER_FLAG_SECONDBUTTON) != 0;
}

void CursorManager::StylusTrace(const wchar_t* fmt, ...) noexcept {
    static const int enabled = []() noexcept -> int {
        wchar_t val[8]{};
        const DWORD n = GetEnvironmentVariableW(L"WIND_STYLUS_LOG", val, 8);
        return (n > 0 && val[0] == L'1') ? 1 : 0;
    }();
    if (!enabled || !fmt) {
        return;
    }
    static wchar_t logPath[MAX_PATH]{};
    if (logPath[0] == L'\0') {
        const DWORD n = GetTempPathW(MAX_PATH, logPath);
        if (n == 0 || n + 18 >= MAX_PATH) {
            return;
        }
        wcscat_s(logPath, L"wind_stylus.log");
    }
    wchar_t body[512]{};
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(body, _TRUNCATE, fmt, args);
    va_end(args);

    FILE* fp = nullptr;
    if (_wfopen_s(&fp, logPath, L"a, ccs=UTF-8") == 0 && fp) {
        fwprintf(fp, L"[%08lu] %ls\n", static_cast<unsigned long>(GetTickCount()), body);
        fclose(fp);
    }
}

void CursorManager::SetWindowClickThrough(HWND hwnd, bool clickThrough) noexcept {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    const LONG_PTR current = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const LONG_PTR next =
        clickThrough ? (current | WS_EX_TRANSPARENT) : (current & ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT));
    if (next != current) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, next);
    }
}

void CursorManager::Reset() noexcept {
    if (eraserCursor_) {
        DestroyIcon(eraserCursor_);
        eraserCursor_ = nullptr;
    }
    cachedRadiusQuarterPx_ = -1;
    cachedScaleQuarter_ = -1;
    cachedWholeStroke_ = false;
    eraserHasRing_ = false;
}

HCURSOR CursorManager::GetEraserCursor() const noexcept {
    return eraserCursor_ ? eraserCursor_ : Arrow();
}

void CursorManager::EnsureEraserCursor(float radiusPx, float dpiScale, bool wholeStroke) {
    const float clampedScale = std::clamp(dpiScale > 0.25f ? dpiScale : 1.0f, 0.5f, 4.0f);
    const float clampedRadius = std::max(radiusPx, kRingMinRadius);

    // Check whether the full outer ring fits within the hardware cursor budget.
    const float outerExtent = clampedRadius + kRingHaloWidth * 0.5f + 2.0f;
    const int ringHalf = static_cast<int>(std::ceil(outerExtent));
    const int ringDim = 2 * ringHalf + 1;
    const bool includeRing = ringDim <= kMaxHardwareEraserDim;

    // Quantize cache keys to 0.25 px so floating noise never causes churn.
    const int radiusKey = includeRing ? static_cast<int>(std::lround(clampedRadius * 4.0f)) : 0;
    const int scaleKey = static_cast<int>(std::lround(clampedScale * 4.0f));
    const bool wholeKey = includeRing ? wholeStroke : false;

    if (eraserCursor_ && radiusKey == cachedRadiusQuarterPx_ && scaleKey == cachedScaleQuarter_ &&
        wholeKey == cachedWholeStroke_ && includeRing == eraserHasRing_) {
        return;
    }

    HCURSOR next = CreateArgbEraserCursor(clampedRadius, clampedScale, wholeStroke, includeRing);
    if (!next && includeRing) {
        // Fallback to center-dot cursor if the larger ARGB cursor failed.
        next = CreateArgbEraserCursor(clampedRadius, clampedScale, wholeStroke, false);
        if (next) {
            if (eraserCursor_) {
                DestroyIcon(eraserCursor_);
            }
            eraserCursor_ = next;
            cachedRadiusQuarterPx_ = 0;
            cachedScaleQuarter_ = scaleKey;
            cachedWholeStroke_ = false;
            eraserHasRing_ = false;
            return;
        }
    }
    if (!next) {
        return; // Keep previous cursor if allocation failed.
    }

    if (eraserCursor_) {
        DestroyIcon(eraserCursor_);
    }
    eraserCursor_ = next;
    cachedRadiusQuarterPx_ = radiusKey;
    cachedScaleQuarter_ = scaleKey;
    cachedWholeStroke_ = wholeKey;
    eraserHasRing_ = includeRing;
}

HCURSOR CursorManager::CreateArgbEraserCursor(float ringRadiusPx,
                                              float dpiScale,
                                              bool wholeStroke,
                                              bool includeRing) {
    const float dotOuterR = std::clamp(kEraserDotRadiusDip * dpiScale, 2.0f, 12.0f);
    const float dotInnerR = dotOuterR * kEraserDotCoreRatio;

    int dim = 32;
    if (includeRing) {
        const float maxExtent = std::max(ringRadiusPx + kRingHaloWidth * 0.5f + 2.0f, dotOuterR + 2.0f);
        const int half = static_cast<int>(std::ceil(maxExtent));
        dim = std::clamp(2 * half + 1, 17, kMaxHardwareEraserDim);
        if ((dim & 1) == 0) {
            dim = std::min(dim + 1, kMaxHardwareEraserDim);
        }
    } else {
        const int half = static_cast<int>(std::ceil(dotOuterR + 2.0f));
        dim = std::clamp(2 * half + 1, 17, 63);
    }

    const int center = dim / 2;

    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = dim;
    bi.bV5Height = -dim; // top-down DIB
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000u;
    bi.bV5GreenMask = 0x0000FF00u;
    bi.bV5BlueMask = 0x000000FFu;
    bi.bV5AlphaMask = 0xFF000000u;

    void* bits = nullptr;
    HDC screenDc = GetDC(nullptr);
    HBITMAP colorBmp = CreateDIBSection(screenDc, reinterpret_cast<const BITMAPINFO*>(&bi),
                                        DIB_RGB_COLORS, &bits, nullptr, 0);
    if (screenDc) {
        ReleaseDC(nullptr, screenDc);
    }
    if (!colorBmp || !bits) {
        if (colorBmp) {
            DeleteObject(colorBmp);
        }
        DebugLogHr(L"CursorManager: CreateDIBSection (eraser)", HRESULT_FROM_WIN32(GetLastError()));
        return nullptr;
    }

    auto* pixels = static_cast<uint32_t*>(bits);
    std::memset(pixels, 0, static_cast<size_t>(dim) * static_cast<size_t>(dim) * sizeof(uint32_t));

    const float haloHalfW = kRingHaloWidth * 0.5f;
    const float innerHalfW = kRingInnerWidth * 0.5f;
    const Rgba haloColor = wholeStroke ? kWholeRingHaloColor : kRingHaloColor;
    const Rgba innerColor = wholeStroke ? kWholeRingInnerColor : kRingInnerColor;

    for (int y = 0; y < dim; ++y) {
        const float dy = static_cast<float>(y - center);
        for (int x = 0; x < dim; ++x) {
            const float dx = static_cast<float>(x - center);
            const float dist = std::hypot(dx, dy);

            PremulRgba out{};

            if (includeRing) {
                const float ringDist = std::fabs(dist - ringRadiusPx);
                if (ringDist <= haloHalfW + 1.0f) {
                    const float dashCov = wholeStroke ? CircleDashCoverage(std::atan2(dy, dx), ringRadiusPx) : 1.0f;
                    if (dashCov > 0.0f) {
                        const float haloCov = SmoothCoverage(ringDist - haloHalfW) * dashCov;
                        const float innerCov = SmoothCoverage(ringDist - innerHalfW) * dashCov;
                        CompositeOver(out, haloColor, haloCov);
                        CompositeOver(out, innerColor, innerCov);
                    }
                }
            }

            // Center dot (black rim + white core, visible on any background).
            if (dist <= dotOuterR + 1.0f) {
                const float rimCov = SmoothCoverage(dist - dotOuterR);
                const float coreCov = SmoothCoverage(dist - dotInnerR);
                CompositeOver(out, kDotRimColor, rimCov);
                CompositeOver(out, kDotCoreColor, coreCov);
            }

            if (out.a > 0.0f) {
                pixels[static_cast<size_t>(y) * static_cast<size_t>(dim) + static_cast<size_t>(x)] =
                    PackPremulBgra(out);
            }
        }
    }

    // All-zero monochrome mask: Windows uses the 32-bit alpha channel in colorBmp.
    HBITMAP maskBmp = CreateBitmap(dim, dim, 1, 1, nullptr);
    if (!maskBmp) {
        DeleteObject(colorBmp);
        DebugLogHr(L"CursorManager: CreateBitmap (eraser mask)", HRESULT_FROM_WIN32(GetLastError()));
        return nullptr;
    }

    ICONINFO iconInfo{};
    iconInfo.fIcon = FALSE;
    iconInfo.xHotspot = static_cast<DWORD>(center);
    iconInfo.yHotspot = static_cast<DWORD>(center);
    iconInfo.hbmMask = maskBmp;
    iconInfo.hbmColor = colorBmp;

    HCURSOR cursor = static_cast<HCURSOR>(CreateIconIndirect(&iconInfo));
    DeleteObject(maskBmp);
    DeleteObject(colorBmp);

    if (!cursor) {
        DebugLogHr(L"CursorManager: CreateIconIndirect (eraser)", HRESULT_FROM_WIN32(GetLastError()));
    }
    return cursor;
}

} // namespace wind
