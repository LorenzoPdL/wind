// Randomized (seeded, reproducible) fuzz test for the pieces of wind_core that
// take untrusted or high-rate input:
//
//   1. AppConfig: random / malformed config.ini text must load without
//      crashing, always sanitize into range, and survive a save/load
//      round trip unchanged.
//   2. StrokeEngine: random tool / config / pointer / undo / redo / erase /
//      clear / Lasso select / move / clone / duplicate / copy / cut / paste /
//      delete / nudge sequences (including NaN, off-canvas and duplicate samples)
//      must never crash, and the incrementally maintained ink layer must
//      match an independent full replay of the vector history pixel for
//      pixel (strictly after history edits, loosely while drawing because
//      incremental segments anti-alias their joins slightly differently).
//   3. A timing report for whole-stroke erasing on a heavy drawing.
//   4. Lasso: a dragged (cached) group must render exactly like the dropped
//      result, and a timing report for complex lasso loops and group drags.
//
// Usage: wind_fuzz_test [seed] [rounds]
// Exit code 0 on success; non-zero with the failing seed / round on stderr.

#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "core/AppConfig.h"
#include "drawing/DrawingTypes.h"
#include "drawing/StrokeEngine.h"
#include "graphics/GraphicsDevice.h"

namespace {

int g_failures = 0;
uint32_t g_seed = 0x5EED1234u;
int g_round = -1;

bool Check(bool condition, const char* expression, int line)
{
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL (line %d, seed 0x%08X, round %d): %s\n", line, g_seed, g_round, expression);
        std::fflush(stderr);
    }
    return condition;
}

#define CHECK(cond) Check((cond), #cond, __LINE__)
#define REQUIRE(cond)       \
    do {                    \
        if (!CHECK(cond)) { \
            return false;   \
        }                   \
    } while (false)

class Rng {
public:
    explicit Rng(uint32_t seed) : engine_(seed) {}
    int Int(int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(engine_); }
    float Float(float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(engine_); }
    bool Chance(double p) { return std::bernoulli_distribution(p)(engine_); }
    template <typename T>
    const T& Pick(const std::vector<T>& items) { return items[static_cast<size_t>(Int(0, static_cast<int>(items.size()) - 1))]; }

private:
    std::mt19937 engine_;
};

// ----------------------------------------------------------------------------
// 1. AppConfig fuzzing
// ----------------------------------------------------------------------------

bool InRange(float v, float lo, float hi)
{
    return std::isfinite(v) && v >= lo - 1e-4f && v <= hi + 1e-4f;
}

bool ConfigIsSane(const wind::AppConfig& c)
{
    bool ok = InRange(c.smoothingStrength, 0.0f, 1.0f) && InRange(c.drawingSensitivity, 0.15f, 2.5f) &&
              InRange(c.highlighterOpacity, 0.15f, 0.75f) && InRange(c.shapeFillAlpha, 0.08f, 0.65f) &&
              InRange(c.rectCornerRadiusDip, 0.0f, 28.0f) && InRange(c.bottomGlowIntensity, 0.0f, 1.5f);
    for (size_t i = 0; i < 3; ++i) {
        ok = ok && InRange(c.penSizesDip[i], 1.5f, 28.0f) && InRange(c.highlighterSizesDip[i], 8.0f, 68.0f) &&
             InRange(c.eraserSizesDip[i], 10.0f, 96.0f);
    }
    for (const D2D1_COLOR_F& col : c.palette) {
        ok = ok && InRange(col.r, 0.0f, 1.0f) && InRange(col.g, 0.0f, 1.0f) && InRange(col.b, 0.0f, 1.0f) &&
             col.a == 1.0f;
    }
    const auto bindingOk = [](const wind::InputBinding& b) {
        if (b.IsEmpty()) {
            return true;
        }
        if ((b.modifiers & ~static_cast<UINT>(MOD_CONTROL | MOD_ALT | MOD_SHIFT)) != 0) {
            return false;
        }
        return b.kind == wind::BindingKind::Key ? (b.code >= 1 && b.code <= 0xFE) : (b.code >= 1 && b.code <= 4);
    };
    for (const wind::ActionBinding* a : { &c.hotkeyToggleFreeze, &c.hotkeyRadialMenu, &c.hotkeyUndo, &c.hotkeyRedo,
                                          &c.hotkeyClear, &c.hotkeyToggleEraser, &c.hotkeyToggleConfig }) {
        ok = ok && bindingOk(a->primary) && bindingOk(a->secondary);
    }
    // Right Click must never become a global freeze shortcut.
    for (const wind::InputBinding* b : { &c.hotkeyToggleFreeze.primary, &c.hotkeyToggleFreeze.secondary }) {
        ok = ok && !(b->kind == wind::BindingKind::MouseButton &&
                     b->code == static_cast<UINT>(wind::MouseBindButton::Right));
    }
    return ok;
}

std::string RandomValue(Rng& rng)
{
    static const std::vector<std::string> kInteresting = {
        "",        "0",          "1",       "-1",       "nan",       "NaN",      "inf",       "-inf",
        "1e39",    "-1e39",      "1e-45",   "0x10",     "true",      "false",    "yes",       "no",
        "0.5",     "  0.25  ",   "3.4e38",  "#FF00FF",  "#ff00ff",   "#GGGGGG",  "#12345",    "#1234567",
        "none",    "key:0x5A",   "key:ctrl+0x5A", "key:ctrl+alt+shift+0xFE", "key:0xFF", "key:0x00", "key:",
        "key:+",   "key:ctrl+",  "mouse:right", "mouse:middle", "mouse:xbutton1", "mouse:shift+xbutton2",
        "mouse:",  "mouse:left", "key:0x41 trailing", "key:zz", "key:ctrl+ctrl+ctrl+0x41",
        "mouse:ctrl+alt+right",
    };
    if (rng.Chance(0.6)) {
        return rng.Pick(kInteresting);
    }
    std::string s;
    const int len = rng.Int(0, 24);
    for (int i = 0; i < len; ++i) {
        s.push_back(static_cast<char>(rng.Int(1, 255))); // any byte except NUL / handled newline below
    }
    for (char& ch : s) {
        if (ch == '\n') {
            ch = ' ';
        }
    }
    return s;
}

bool FuzzConfig(Rng& rng, int iterations)
{
    static const std::vector<std::string> kKeys = {
        "smoothing_enabled", "smoothing_strength", "drawing_sensitivity", "sensitivity_always_while_frozen",
        "eraser_whole_stroke", "highlighter_opacity", "pen_size_0", "pen_size_1", "pen_size_2",
        "highlighter_size_0", "highlighter_size_1", "highlighter_size_2", "eraser_size_0", "eraser_size_1",
        "eraser_size_2", "shape_filled", "shape_fill_alpha", "shape_dashed", "rect_corner_radius",
        "arrow_double_headed", "hotkey_toggle_freeze", "hotkey_toggle_freeze_2", "hotkey_radial_menu",
        "hotkey_radial_menu_2", "hotkey_undo", "hotkey_undo_2", "hotkey_redo", "hotkey_redo_2", "hotkey_clear",
        "hotkey_clear_2", "hotkey_toggle_eraser", "hotkey_toggle_eraser_2", "hotkey_toggle_config",
        "hotkey_toggle_config_2", "palette_0", "palette_5", "palette_6", "palette_", "palette_x",
        "show_bottom_glow", "bottom_glow_intensity", "remember_canvas_state", "pen_pressure_enabled", "show_ui_in_capture", "unknown_key",
    };

    wchar_t tempDir[MAX_PATH]{};
    REQUIRE(GetTempPathW(MAX_PATH, tempDir) != 0);
    const std::wstring inPath = std::wstring(tempDir) + L"wind_fuzz_config_in.ini";
    const std::wstring outPath = std::wstring(tempDir) + L"wind_fuzz_config_out.ini";

    for (int i = 0; i < iterations; ++i) {
        g_round = i;
        std::string text;
        const int lines = rng.Int(0, 60);
        for (int l = 0; l < lines; ++l) {
            switch (rng.Int(0, 9)) {
            case 0:
                text += "# comment\n";
                break;
            case 1:
                text += "[section]\n";
                break;
            case 2:
                text += RandomValue(rng) + "\n"; // no '=' at all
                break;
            case 3:
                text += "=" + RandomValue(rng) + "\r\n"; // empty key, CRLF
                break;
            default:
                text += (rng.Chance(0.2) ? "  " : "") + rng.Pick(kKeys) + (rng.Chance(0.2) ? " = " : "=") +
                        RandomValue(rng) + (rng.Chance(0.3) ? "\r\n" : "\n");
                break;
            }
        }
        if (rng.Chance(0.1)) {
            text.append(static_cast<size_t>(rng.Int(1, 70000)), 'x'); // a very long last line
        }
        {
            std::ofstream f(inPath, std::ios::binary | std::ios::trunc);
            f.write(text.data(), static_cast<std::streamsize>(text.size()));
        }

        wind::AppConfig loaded;
        CHECK(wind::LoadConfig(loaded, inPath));
        if (!CHECK(ConfigIsSane(loaded))) {
            return false;
        }

        // Display labels must be producible for every surviving binding.
        for (const wind::ActionBinding* a : { &loaded.hotkeyToggleFreeze, &loaded.hotkeyUndo, &loaded.hotkeyRadialMenu }) {
            CHECK(!wind::FormatActionBinding(*a).empty());
        }

        REQUIRE(wind::SaveConfig(loaded, outPath));
        wind::AppConfig reloaded;
        REQUIRE(wind::LoadConfig(reloaded, outPath));
        if (!CHECK(reloaded == loaded)) {
            return false;
        }
    }

    // Programmatic configs (e.g. a slider bug) must also sanitize NaN / inf.
    wind::AppConfig poisoned;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    poisoned.smoothingStrength = nan;
    poisoned.drawingSensitivity = inf;
    poisoned.highlighterOpacity = -inf;
    poisoned.penSizesDip = { nan, inf, -inf };
    poisoned.highlighterSizesDip = { nan, nan, nan };
    poisoned.eraserSizesDip = { inf, nan, 0.0f };
    poisoned.shapeFillAlpha = nan;
    poisoned.rectCornerRadiusDip = nan;
    poisoned.bottomGlowIntensity = nan;
    poisoned.palette[0] = D2D1::ColorF(nan, inf, -inf, nan);
    poisoned.Sanitize();
    CHECK(ConfigIsSane(poisoned));

    DeleteFileW(inPath.c_str());
    DeleteFileW(outPath.c_str());
    g_round = -1;
    return true;
}

// ----------------------------------------------------------------------------
// 2. StrokeEngine fuzzing with a full-replay pixel oracle
// ----------------------------------------------------------------------------

struct InkSurface {
    wind::ComPtr<ID2D1BitmapRenderTarget> target;
    wind::ComPtr<ID2D1Bitmap1> readback;
};

bool CreateInkSurface(wind::GraphicsDevice& graphics, UINT w, UINT h, InkSurface& out)
{
    const D2D1_SIZE_U size = D2D1::SizeU(w, h);
    const D2D1_PIXEL_FORMAT fmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    REQUIRE(SUCCEEDED(graphics.GetD2DContext()->CreateCompatibleRenderTarget(
        nullptr, &size, &fmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &out.target)));
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, fmt);
    REQUIRE(SUCCEEDED(graphics.GetD2DContext()->CreateBitmap(size, nullptr, 0, props, &out.readback)));
    return true;
}

void ClearSurface(InkSurface& s)
{
    s.target->BeginDraw();
    s.target->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    s.target->EndDraw();
}

bool ReadPixels(InkSurface& s, UINT w, UINT h, std::vector<uint8_t>& out)
{
    wind::ComPtr<ID2D1Bitmap> bitmap;
    s.target->GetBitmap(&bitmap);
    REQUIRE(bitmap);
    REQUIRE(SUCCEEDED(s.readback->CopyFromBitmap(nullptr, bitmap.Get(), nullptr)));
    D2D1_MAPPED_RECT mapped{};
    REQUIRE(SUCCEEDED(s.readback->Map(D2D1_MAP_OPTIONS_READ, &mapped)));
    out.resize(static_cast<size_t>(w) * h * 4);
    for (UINT y = 0; y < h; ++y) {
        std::copy_n(mapped.bits + static_cast<size_t>(y) * mapped.pitch, static_cast<size_t>(w) * 4,
                    out.data() + static_cast<size_t>(y) * w * 4);
    }
    s.readback->Unmap();
    return true;
}

struct PixelDiff {
    int maxDelta = 0;
    size_t bigDiffs = 0; // channel delta > 64
    size_t anyDiffs = 0; // channel delta > 2
};

PixelDiff Compare(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
{
    PixelDiff d;
    for (size_t i = 0; i + 3 < a.size(); i += 4) {
        int m = 0;
        for (size_t c = 0; c < 4; ++c) {
            m = std::max(m, std::abs(static_cast<int>(a[i + c]) - static_cast<int>(b[i + c])));
        }
        d.maxDelta = std::max(d.maxDelta, m);
        d.bigDiffs += (m > 64) ? 1u : 0u;
        d.anyDiffs += (m > 2) ? 1u : 0u;
    }
    return d;
}

// Composes one presented frame the way FreezeCanvas::RenderLayers() does:
// opaque backdrop, ink layer, live overlay, all clipped to the dirty rect.
bool ComposeFrame(ID2D1Factory1* factory, wind::StrokeEngine& engine, InkSurface& ink, InkSurface& frame,
                  const wind::DirtyUpdate& update, const D2D1_COLOR_F& backdrop)
{
    if (!update.needsRender) {
        return true;
    }
    wind::ComPtr<ID2D1DeviceContext> context;
    REQUIRE(SUCCEEDED(frame.target->QueryInterface(IID_PPV_ARGS(&context))));
    wind::ComPtr<ID2D1Bitmap> inkBitmap;
    ink.target->GetBitmap(&inkBitmap);
    REQUIRE(inkBitmap);
    const D2D1_SIZE_F size = inkBitmap->GetSize();
    const D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, size.width, size.height);
    const bool clipped = update.needsRender && !update.fullRedraw;
    context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    context->SetTransform(D2D1::Matrix3x2F::Identity());
    context->BeginDraw();
    D2D1_RECT_F clipRect{};
    if (clipped) {
        const RECT& r = update.dirtyRect;
        clipRect = D2D1::RectF(static_cast<float>(r.left), static_cast<float>(r.top),
                               static_cast<float>(r.right), static_cast<float>(r.bottom));
        context->PushAxisAlignedClip(clipRect, D2D1_ANTIALIAS_MODE_ALIASED);
    }
    context->Clear(backdrop);
    context->DrawBitmap(inkBitmap.Get(), &full, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr);
    engine.RenderLiveOverlay(factory, context.Get(), clipped ? &clipRect : nullptr);
    if (clipped) {
        context->PopAxisAlignedClip();
    }
    REQUIRE(SUCCEEDED(context->EndDraw()));
    return true;
}

class EngineFuzzer {
public:
    EngineFuzzer(wind::GraphicsDevice& graphics, Rng& rng) : graphics_(graphics), rng_(rng) {}

    bool Init()
    {
        return CreateInkSurface(graphics_, kW, kH, live_) && CreateInkSurface(graphics_, kW, kH, oracle_) &&
               CreateInkSurface(graphics_, kW, kH, frame_);
    }

    bool RunRound(int round)
    {
        g_round = round;
        dpi_ = rng_.Pick(std::vector<float>{ 1.0f, 1.25f, 1.5f, 2.0f });
        engine_ = wind::StrokeEngine{};
        engine_.ResetSession(kW, kH, dpi_);
        log_.clear();
        ClearSurface(live_);
        RandomizeConfig();

        const int ops = rng_.Int(40, 140);
        for (int op = 0; op < ops; ++op) {
            REQUIRE(Step());
        }
        if (engine_.IsDrawing()) {
            engine_.EndStroke(Point(), false);
        }
        Flush();
        REQUIRE(VerifyLoose("end of round"));
        REQUIRE(VerifyUndoRedoRoundTrip());
        engine_.ClearDeviceResources();
        return true;
    }

    size_t strictChecks = 0;
    int worstStrictDelta = 0;
    size_t worstStrictPixels = 0;
    size_t looseChecks = 0;
    int worstLooseDelta = 0;
    size_t worstLooseBig = 0;
    size_t lassoEdits = 0;     // Lasso operations that changed the drawing or the selection
    size_t lassoSelected = 0;  // strokes selected by those operations, summed

private:
    static constexpr UINT kW = 480;
    static constexpr UINT kH = 320;
    static constexpr float kSelectClickTravelDip = 6.0f; // StrokeEngine's click-vs-drag threshold
    float dpi_ = 1.0f;

    void RandomizeConfig()
    {
        wind::AppConfig cfg = wind::AppConfig::Default();
        cfg.smoothingEnabled = rng_.Chance(0.7);
        cfg.smoothingStrength = rng_.Float(0.0f, 1.0f);
        cfg.eraserWholeStroke = rng_.Chance(0.5);
        cfg.penPressureEnabled = rng_.Chance(0.5);
        cfg.shapeFilled = rng_.Chance(0.4);
        cfg.shapeDashed = rng_.Chance(0.3);
        cfg.arrowDoubleHeaded = rng_.Chance(0.3);
        cfg.rectCornerRadiusDip = rng_.Float(0.0f, 28.0f);
        cfg.highlighterOpacity = rng_.Float(0.15f, 0.75f);
        engine_.SetConfig(cfg);
    }

    D2D1_POINT_2F Point()
    {
        if (rng_.Chance(0.01)) {
            return D2D1::Point2F(std::numeric_limits<float>::quiet_NaN(), 10.0f);
        }
        if (rng_.Chance(0.04)) {
            return D2D1::Point2F(rng_.Float(-400.0f, kW + 400.0f), rng_.Float(-400.0f, kH + 400.0f));
        }
        cursor_.x = std::clamp(cursor_.x + rng_.Float(-30.0f, 30.0f), -20.0f, kW + 20.0f);
        cursor_.y = std::clamp(cursor_.y + rng_.Float(-30.0f, 30.0f), -20.0f, kH + 20.0f);
        return cursor_;
    }

    float Pressure() { return rng_.Chance(0.2) ? -1.0f : rng_.Float(0.0f, 1.0f); }

    wind::DirtyUpdate Flush() { return engine_.FlushToInkTarget(Factory(), live_.target.Get()); }

    // A frame boundary that also renders the live overlay (lasso loop,
    // dragged group from its cached bitmap) the way the canvas presents it.
    void Present()
    {
        const wind::DirtyUpdate u = Flush();
        if (u.needsRender) {
            ComposeFrame(Factory(), engine_, live_, frame_, u, D2D1::ColorF(0.3f, 0.3f, 0.3f, 1.0f));
        }
    }

    // Operation trace for the current round, printed when a check fails.
    void Log(const char* op)
    {
        char line[160]{};
        std::snprintf(line, sizeof(line), "%-18s tool=%d drawing=%d wholeStroke=%d strokes=%zu undo=%d redo=%d", op,
                      static_cast<int>(engine_.GetState().tool), engine_.IsDrawing() ? 1 : 0,
                      engine_.GetConfig().eraserWholeStroke ? 1 : 0, engine_.GetStrokeCount(),
                      engine_.GetState().canUndo ? 1 : 0, engine_.GetState().canRedo ? 1 : 0);
        log_.emplace_back(line);
    }

    void DumpLog() const
    {
        std::fprintf(stderr, "  operation trace (state BEFORE each op):\n");
        for (const std::string& line : log_) {
            std::fprintf(stderr, "    %s\n", line.c_str());
        }
    }

    std::vector<std::string> log_;

    bool Step()
    {
        const int r = rng_.Int(0, 99);
        if (engine_.IsDrawing()) {
            if (r < 70) {
                Log("add point"); engine_.AddStrokePoint(Point(), rng_.Chance(0.08), Pressure());
            } else if (r < 85) {
                Present(); // a frame boundary mid-stroke
            } else if (r < 93) {
                Log("end stroke"); engine_.EndStroke(Point(), rng_.Chance(0.1), Pressure());
                Flush();
            } else if (r < 96) {
                Log("cancel"); engine_.CancelActiveStroke();
                Flush();
            } else if (r < 98) {
                Log("undo mid-drag"); engine_.Undo(Factory(), live_.target.Get());
                Flush();
            } else {
                Log("set tool mid-drag"); engine_.SetTool(RandomTool());
                Flush();
            }
            return true;
        }

        if (r < 55) {
            engine_.SetTool(RandomTool());
            engine_.SetBrushSize(static_cast<wind::BrushSize>(rng_.Int(0, 2)));
            engine_.SetColorIndex(rng_.Int(-2, 8));
            cursor_ = D2D1::Point2F(rng_.Float(0.0f, kW), rng_.Float(0.0f, kH));
            Log("begin"); engine_.BeginStroke(Point(), rng_.Chance(0.1), Pressure(), rng_.Chance(0.25));
            return true;
        }
        if (r < 64) {
            Log("undo"); return HistoryOp([this] { engine_.Undo(Factory(), live_.target.Get()); }, "undo");
        }
        if (r < 72) {
            Log("redo"); return HistoryOp([this] { engine_.Redo(Factory(), live_.target.Get()); }, "redo");
        }
        if (r < 74) {
            Log("clear"); engine_.ClearAll(live_.target.Get());
            Flush();
            return true;
        }
        if (r < 78) {
            RandomizeConfig();
            return true;
        }
        if (r < 90) {
            return HistoryOp([this] { SelectionOp(); }, "lasso edit");
        }
        if (r < 95) {
            // A whole-stroke eraser swipe with the region replay path under test.
            wind::AppConfig cfg = engine_.GetConfig();
            cfg.eraserWholeStroke = true;
            engine_.SetConfig(cfg);
            engine_.SetTool(wind::ToolType::Eraser);
            return HistoryOp(
                [this] {
                    cursor_ = D2D1::Point2F(rng_.Float(0.0f, kW), rng_.Float(0.0f, kH));
                    Log("whole erase begin"); engine_.BeginStroke(Point(), false);
                    const int n = rng_.Int(1, 25);
                    for (int i = 0; i < n; ++i) {
                        engine_.AddStrokePoint(Point(), false);
                        if (rng_.Chance(0.3)) {
                            Flush();
                        }
                    }
                    if (rng_.Chance(0.1)) {
                        Log("whole erase cancel"); engine_.CancelActiveStroke();
                    } else {
                        Log("whole erase end"); engine_.EndStroke(Point(), false);
                    }
                },
                "whole-stroke erase");
        }
        engine_.UpdateCursor(Point(), rng_.Chance(0.8));
        engine_.SetVirtualCursor(Point(), rng_.Chance(0.3));
        Flush();
        return true;
    }

    wind::ToolType RandomTool()
    {
        return static_cast<wind::ToolType>(rng_.Int(0, static_cast<int>(wind::kToolTypeCount) - 1));
    }

    // A point inside the current selection box (avoiding corner handles), if random probing finds one.
    bool PointInSelection(D2D1_POINT_2F& out)
    {
        for (int i = 0; i < 200 && engine_.HasSelection(); ++i) {
            out = D2D1::Point2F(rng_.Float(0.0f, kW), rng_.Float(0.0f, kH));
            if (engine_.IsPointInSelection(out) &&
                engine_.HitTestSelectionHandle(out) == wind::SelectionHandle::None) {
                return true;
            }
        }
        return false;
    }

    // Drags from `from` through random samples, with frame boundaries in
    // between so the hidden-selection region replay runs mid-drag.
    void Drag(D2D1_POINT_2F from, bool shift, bool alt, int samples)
    {
        cursor_ = from;
        engine_.BeginStroke(from, shift, -1.0f, alt);
        for (int i = 0; i < samples; ++i) {
            engine_.AddStrokePoint(Point(), rng_.Chance(0.2) ? !shift : shift);
            if (rng_.Chance(0.1)) {
                Log("  device lost mid-drag"); engine_.ClearDeviceResources();
            }
            if (rng_.Chance(0.3)) {
                Present();
            }
        }
        if (rng_.Chance(0.08)) {
            Log("  drag cancel"); engine_.CancelActiveStroke();
        } else {
            engine_.EndStroke(Point(), shift);
        }
    }

    // A rough random ellipse loop or a self-intersecting scribble (Shift: add
    // to the selection). Once the loop shows, every pointer move must queue a
    // frame: moves inside the loop's existing bounds used to freeze it.
    void LassoLoop(bool shift)
    {
        const D2D1_POINT_2F c = D2D1::Point2F(rng_.Float(0.0f, kW), rng_.Float(0.0f, kH));
        const float rx = rng_.Float(4.0f, 240.0f);
        const float ry = rng_.Float(4.0f, 160.0f);
        const bool scribble = rng_.Chance(0.35);
        const D2D1_POINT_2F start = scribble ? c : D2D1::Point2F(c.x + rx, c.y);
        engine_.BeginStroke(start, shift);
        const int n = scribble ? rng_.Int(20, 200) : rng_.Int(3, 40);
        D2D1_POINT_2F prev = start;
        D2D1_POINT_2F walk = c;
        float travel = 0.0f;
        for (int i = 1; i <= n; ++i) {
            D2D1_POINT_2F p{};
            if (scribble) {
                walk.x = std::clamp(walk.x + rng_.Float(-25.0f, 25.0f), c.x - rx, c.x + rx);
                walk.y = std::clamp(walk.y + rng_.Float(-25.0f, 25.0f), c.y - ry, c.y + ry);
                p = walk;
            } else {
                const float a = 6.2832f * static_cast<float>(i) / static_cast<float>(n);
                p = D2D1::Point2F(c.x + rx * std::cos(a) + rng_.Float(-6.0f, 6.0f),
                                  c.y + ry * std::sin(a) + rng_.Float(-6.0f, 6.0f));
            }
            const bool alreadyQueued = engine_.HasPendingUpdate();
            engine_.AddStrokePoint(p, shift);
            travel = std::max(travel, std::hypot(p.x - start.x, p.y - start.y));
            // A press on a corner handle or inside the selection box starts a scale/move instead.
            const bool loopVisible = !engine_.IsDraggingSelection() && !engine_.IsScalingSelection() &&
                                     travel >= kSelectClickTravelDip * dpi_ + 0.01f;
            if (loopVisible && !alreadyQueued && (p.x != prev.x || p.y != prev.y) &&
                !CHECK(engine_.HasPendingUpdate())) {
                std::fprintf(stderr, "  lasso move %d to (%.1f, %.1f) queued no frame\n", i, p.x, p.y);
            }
            prev = p;
            if (rng_.Chance(0.4)) {
                Present();
            }
        }
        engine_.EndStroke(scribble ? start : D2D1::Point2F(c.x + rx, c.y), shift);
    }

    // One random Lasso operation. Every edit must leave the incrementally
    // maintained ink layer equal to a full replay (checked by HistoryOp).
    void SelectionOp()
    {
        const int op = rng_.Int(0, 12);
        engine_.SetTool(wind::ToolType::Lasso);
        const size_t strokesBefore = engine_.GetStrokeCount();
        const size_t selectedBefore = engine_.GetSelectedCount();
        bool applied = false;
        D2D1_POINT_2F inside{};
        const bool needsSelection = op >= 3 && (op <= 10 || op == 12) && op != 8;
        if (needsSelection && !engine_.HasSelection()) {
            if (rng_.Chance(0.5)) {
                Log("  pre-select all"); engine_.SelectAll();
            } else {
                Log("  pre-select lasso"); LassoLoop(false);
            }
        }
        switch (op) {
        case 0:
            Log("select all"); applied = engine_.SelectAll();
            break;
        case 1:
            Log("lasso loop");
            LassoLoop(rng_.Chance(0.3));
            break;
        case 2: {
            Log("click select");
            const D2D1_POINT_2F p = D2D1::Point2F(rng_.Float(0.0f, kW), rng_.Float(0.0f, kH));
            const bool shift = rng_.Chance(0.3);
            engine_.BeginStroke(p, shift);
            engine_.EndStroke(p, shift);
            break;
        }
        case 3:
        case 4:
            if (PointInSelection(inside)) {
                Log(op == 3 ? "move drag" : "clone drag");
                Drag(inside, rng_.Chance(0.3), op == 4, rng_.Int(1, 20));
                applied = true;
            }
            break;
        case 5:
            Log("duplicate"); applied = engine_.DuplicateSelection();
            break;
        case 6:
            Log("copy"); applied = engine_.CopySelection();
            break;
        case 7:
            Log("cut"); applied = engine_.CutSelection();
            break;
        case 8: {
            Log("paste");
            const D2D1_POINT_2F target = Point();
            applied = engine_.PasteClipboard(rng_.Chance(0.5) ? &target : nullptr);
            break;
        }
        case 9:
            Log("delete"); applied = engine_.DeleteSelection();
            break;
        case 10:
            Log("nudge"); applied = engine_.NudgeSelection(rng_.Float(-12.0f, 12.0f), rng_.Float(-12.0f, 12.0f));
            break;
        case 12: {
            const D2D1_RECT_F box = engine_.GetSelectionBox();
            if (box.right > box.left && box.bottom > box.top) {
                const int corner = rng_.Int(0, 3);
                const D2D1_POINT_2F handlePt = D2D1::Point2F(
                    (corner == 1 || corner == 2) ? box.right : box.left,
                    (corner == 2 || corner == 3) ? box.bottom : box.top);
                if (engine_.HitTestSelectionHandle(handlePt) != wind::SelectionHandle::None) {
                    Log("scale drag");
                    Drag(handlePt, rng_.Chance(0.5), false, rng_.Int(1, 20));
                    applied = true;
                }
            }
            break;
        }
        default:
            Log("clear selection"); applied = engine_.ClearSelection();
            break;
        }
        if (applied || engine_.GetStrokeCount() != strokesBefore || engine_.GetSelectedCount() != selectedBefore) {
            ++lassoEdits;
            lassoSelected += engine_.GetSelectedCount();
        }
        CHECK(engine_.GetSelectedCount() == engine_.GetState().selectedCount);
        CHECK(engine_.GetSelectedCount() <= engine_.GetStrokeCount());
    }
    ID2D1Factory1* Factory() const { return graphics_.GetD2DFactory(); }

    // Runs a history-editing operation starting from a replay-exact live
    // layer; afterwards the live layer must equal a full replay exactly.
    template <typename Fn>
    bool HistoryOp(Fn&& fn, const char* what)
    {
        Resync();
        fn();
        Flush();
        return VerifyStrict(what);
    }

    // Rebuilds the live layer with a full replay (removes incremental AA drift).
    void Resync()
    {
        Flush();
        if (engine_.GetStrokeCount() == 0) {
            ClearSurface(live_);
            return;
        }
        engine_.ClearDeviceResources();
        Flush();
    }

    bool Oracle(std::vector<uint8_t>& livePixels, std::vector<uint8_t>& oraclePixels, bool resyncLive = true)
    {
        REQUIRE(ReadPixels(live_, kW, kH, livePixels));
        ClearSurface(oracle_);
        if (engine_.GetStrokeCount() > 0) {
            engine_.ClearDeviceResources(); // forces a full replay
            engine_.FlushToInkTarget(Factory(), oracle_.target.Get());
        }
        REQUIRE(ReadPixels(oracle_, kW, kH, oraclePixels));
        if (!resyncLive) {
            return true; // the engine state now matches the oracle; the live layer keeps any drift
        }
        // Make the live layer current again (it is the engine's target).
        engine_.ClearDeviceResources();
        if (engine_.GetStrokeCount() == 0) {
            ClearSurface(live_);
        }
        Flush();
        return true;
    }

    // A region replay re-rasterizes anti-aliased fringes within ~2 px of its
    // axis-aligned clip edge slightly differently than an unclipped pass
    // (measured: a few px, delta <= 16/255). Missing or stale ink, even a
    // 15%-opacity highlighter, differs on far more pixels.
    static bool WithinClipFringeTolerance(const PixelDiff& d, size_t maxPixels)
    {
        return d.maxDelta <= 48 && d.anyDiffs <= maxPixels;
    }

    bool VerifyStrict(const char* what)
    {
        if (engine_.IsDrawing()) {
            return true;
        }
        std::vector<uint8_t> a;
        std::vector<uint8_t> b;
        REQUIRE(Oracle(a, b));
        const PixelDiff d = Compare(a, b);
        ++strictChecks;
        worstStrictDelta = std::max(worstStrictDelta, d.maxDelta);
        worstStrictPixels = std::max(worstStrictPixels, d.anyDiffs);
        const bool ok = WithinClipFringeTolerance(d, 32);
        if (!ok) {
            std::fprintf(stderr, "  %s: live ink != full replay (%zu px differ, max delta %d)\n", what, d.anyDiffs,
                         d.maxDelta);
            PrintFirstDiffs(a, b);
            DumpLog();
        }
        return CHECK(ok);
    }

    static void PrintFirstDiffs(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
    {
        int printed = 0;
        for (size_t i = 0; i + 3 < a.size() && printed < 6; i += 4) {
            int m = 0;
            for (size_t c = 0; c < 4; ++c) {
                m = std::max(m, std::abs(static_cast<int>(a[i + c]) - static_cast<int>(b[i + c])));
            }
            if (m > 2) {
                const size_t px = i / 4;
                std::fprintf(stderr, "    (%zu, %zu) live BGRA %u,%u,%u,%u  replay %u,%u,%u,%u\n", px % kW, px / kW,
                             a[i], a[i + 1], a[i + 2], a[i + 3], b[i], b[i + 1], b[i + 2], b[i + 3]);
                ++printed;
            }
        }
    }

    bool VerifyLoose(const char* what)
    {
        std::vector<uint8_t> a;
        std::vector<uint8_t> b;
        REQUIRE(Oracle(a, b));
        const PixelDiff d = Compare(a, b);
        ++looseChecks;
        worstLooseDelta = std::max(worstLooseDelta, d.maxDelta);
        worstLooseBig = std::max(worstLooseBig, d.bigDiffs);
        // Incremental joins may differ by a few AA pixels; missing or stale
        // ink differs by hundreds.
        if (d.bigDiffs > 64) {
            std::fprintf(stderr, "  %s: %zu px differ by > 64 (max delta %d)\n", what, d.bigDiffs, d.maxDelta);
        }
        return CHECK(d.bigDiffs <= 64);
    }

    bool VerifyUndoRedoRoundTrip()
    {
        Resync();
        std::vector<uint8_t> before;
        REQUIRE(ReadPixels(live_, kW, kH, before));
        const size_t count = engine_.GetStrokeCount();
        int undone = 0;
        bool reportedDrift = false;
        // Region replays chain here without any resync, so check every step
        // against a full replay and name the first step that drifts.
        const auto checkStep = [&](const char* what, int step) {
            std::vector<uint8_t> a;
            std::vector<uint8_t> b;
            if (reportedDrift || !Oracle(a, b, false)) {
                return;
            }
            const PixelDiff d = Compare(a, b);
            if (!WithinClipFringeTolerance(d, 32)) {
                reportedDrift = true;
                std::fprintf(stderr, "  first drift at %s step %d (strokes=%zu): %zu px, max delta %d\n", what, step,
                             engine_.GetStrokeCount(), d.anyDiffs, d.maxDelta);
                PrintFirstDiffs(a, b);
            }
        };
        while (engine_.Undo(Factory(), live_.target.Get())) {
            Flush();
            checkStep("undo", undone);
            REQUIRE(++undone < 100000);
        }
        CHECK(!engine_.GetState().canUndo);
        CHECK(engine_.GetStrokeCount() == 0); // history covers every stroke since the last clear
        const bool hadPendingRedo = undone == 0 && engine_.GetState().canRedo;
        // Redo exactly what was undone: older undone actions may still sit
        // beyond the starting point on the redo stack.
        for (int i = 0; i < undone; ++i) {
            CHECK(engine_.Redo(Factory(), live_.target.Get()));
            Flush();
            checkStep("redo", i);
        }
        CHECK(engine_.GetState().canUndo == (undone > 0));
        CHECK(engine_.GetState().canRedo == (hadPendingRedo || engine_.GetState().canRedo));
        if (!CHECK(engine_.GetStrokeCount() == count)) {
            std::fprintf(stderr, "  stroke count %zu before undo-all/redo-all, %zu after\n", count,
                         engine_.GetStrokeCount());
            DumpLog();
        }
        std::vector<uint8_t> after;
        REQUIRE(ReadPixels(live_, kW, kH, after));
        const PixelDiff d = Compare(before, after);
        const bool ok = WithinClipFringeTolerance(d, 64);
        if (!ok) {
            std::fprintf(stderr, "  undo-all/redo-all changed %zu px (max delta %d)\n", d.anyDiffs, d.maxDelta);
            DumpLog();
        }
        return CHECK(ok);
    }

    wind::GraphicsDevice& graphics_;
    Rng& rng_;
    wind::StrokeEngine engine_;
    InkSurface live_;
    InkSurface oracle_;
    InkSurface frame_; // presented frames (ink + live overlay)
    D2D1_POINT_2F cursor_{ 100.0f, 100.0f };
};

// Diagnostic: does D2D render each primitive identically with and without an
// axis-aligned clip (inside the clip)? Prints the worst delta per primitive.
void ProbeClipConsistency(wind::GraphicsDevice& graphics)
{
    constexpr UINT kW = 200;
    constexpr UINT kH = 200;
    InkSurface full;
    InkSurface clipped;
    if (!CreateInkSurface(graphics, kW, kH, full) || !CreateInkSurface(graphics, kW, kH, clipped)) {
        return;
    }
    wind::ComPtr<ID2D1SolidColorBrush> brushFull;
    wind::ComPtr<ID2D1SolidColorBrush> brushClip;
    full.target->CreateSolidColorBrush(D2D1::ColorF(0.2f, 0.8f, 0.3f, 1.0f), &brushFull);
    clipped.target->CreateSolidColorBrush(D2D1::ColorF(0.2f, 0.8f, 0.3f, 1.0f), &brushClip);
    wind::ComPtr<ID2D1StrokeStyle> round;
    graphics.GetD2DFactory()->CreateStrokeStyle(
        D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                    D2D1_LINE_JOIN_ROUND),
        nullptr, 0, &round);

    using DrawFn = void (*)(ID2D1RenderTarget*, ID2D1Brush*, ID2D1StrokeStyle*);
    struct Probe {
        const char* name;
        DrawFn draw;
    };
    const Probe probes[] = {
        { "DrawRectangle", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle* s) {
              t->DrawRectangle(D2D1::RectF(43.2f, 18.4f, 67.1f, 180.5f), b, 9.0f, s);
          } },
        { "FillRectangle", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle*) {
              t->FillRectangle(D2D1::RectF(43.2f, 18.4f, 67.1f, 180.5f), b);
          } },
        { "DrawRoundedRectangle", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle* s) {
              t->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(43.2f, 18.4f, 67.1f, 180.5f), 6.0f, 6.0f), b,
                                      9.0f, s);
          } },
        { "DrawEllipse", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle* s) {
              t->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(100.3f, 100.7f), 40.2f, 70.1f), b, 9.0f, s);
          } },
        { "DrawLine", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle* s) {
              t->DrawLine(D2D1::Point2F(43.2f, 18.4f), D2D1::Point2F(45.7f, 180.5f), b, 9.0f, s);
          } },
        { "FillEllipse", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle*) {
              t->FillEllipse(D2D1::Ellipse(D2D1::Point2F(100.3f, 100.7f), 40.2f, 70.1f), b);
          } },
        { "FillRoundedRectangle", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle*) {
              t->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(43.2f, 18.4f, 67.1f, 180.5f), 6.0f, 6.0f), b);
          } },
        { "DrawGeometry(rounded)", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle* s) {
              wind::ComPtr<ID2D1Factory> f;
              t->GetFactory(&f);
              wind::ComPtr<ID2D1RoundedRectangleGeometry> g;
              f->CreateRoundedRectangleGeometry(
                  D2D1::RoundedRect(D2D1::RectF(43.2f, 18.4f, 67.1f, 180.5f), 6.0f, 6.0f), &g);
              t->DrawGeometry(g.Get(), b, 9.0f, s);
          } },
        { "FillGeometry(rounded)", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle*) {
              wind::ComPtr<ID2D1Factory> f;
              t->GetFactory(&f);
              wind::ComPtr<ID2D1RoundedRectangleGeometry> g;
              f->CreateRoundedRectangleGeometry(
                  D2D1::RoundedRect(D2D1::RectF(43.2f, 18.4f, 67.1f, 180.5f), 6.0f, 6.0f), &g);
              t->FillGeometry(g.Get(), b);
          } },
    };
    static wind::ComPtr<ID2D1StrokeStyle> s_dashed;
    if (!s_dashed) {
        const float dashes[] = { 3.0f, 2.2f };
        graphics.GetD2DFactory()->CreateStrokeStyle(
            D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                        D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_CUSTOM),
            dashes, 2, &s_dashed);
    }
    const Probe extra[] = {
        { "DrawRectangle dashed", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle*) {
              t->DrawRectangle(D2D1::RectF(43.2f, 18.4f, 67.1f, 180.5f), b, 9.0f, s_dashed.Get());
          } },
        { "DrawEllipse dashed", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle*) {
              t->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(100.3f, 100.7f), 40.2f, 70.1f), b, 9.0f, s_dashed.Get());
          } },
        { "DrawLine dashed", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle*) {
              t->DrawLine(D2D1::Point2F(43.2f, 18.4f), D2D1::Point2F(95.7f, 180.5f), b, 9.0f, s_dashed.Get());
          } },
        { "DrawGeometry(path)", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle* s) {
              wind::ComPtr<ID2D1Factory> f;
              t->GetFactory(&f);
              wind::ComPtr<ID2D1PathGeometry> g;
              f->CreatePathGeometry(&g);
              wind::ComPtr<ID2D1GeometrySink> sink;
              g->Open(&sink);
              sink->BeginFigure(D2D1::Point2F(30.3f, 20.1f), D2D1_FIGURE_BEGIN_HOLLOW);
              for (int i = 1; i < 40; ++i) {
                  sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
                      D2D1::Point2F(30.3f + i * 3.9f, 20.1f + 60.0f * std::sin(i * 0.4f) + i * 2.0f),
                      D2D1::Point2F(32.0f + i * 3.9f, 22.0f + 60.0f * std::sin(i * 0.4f + 0.2f) + i * 2.0f)));
              }
              sink->EndFigure(D2D1_FIGURE_END_OPEN);
              sink->Close();
              t->DrawGeometry(g.Get(), b, 9.0f, s);
          } },
        { "Widened rounded (fix)", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle* s) {
              wind::ComPtr<ID2D1Factory> f;
              t->GetFactory(&f);
              wind::ComPtr<ID2D1RoundedRectangleGeometry> rr;
              f->CreateRoundedRectangleGeometry(
                  D2D1::RoundedRect(D2D1::RectF(43.2f, 18.4f, 67.1f, 180.5f), 6.0f, 6.0f), &rr);
              wind::ComPtr<ID2D1PathGeometry> g;
              f->CreatePathGeometry(&g);
              wind::ComPtr<ID2D1GeometrySink> sink;
              g->Open(&sink);
              sink->SetFillMode(D2D1_FILL_MODE_WINDING);
              rr->Widen(9.0f, s, nullptr, D2D1_DEFAULT_FLATTENING_TOLERANCE, sink.Get());
              sink->Close();
              t->FillGeometry(g.Get(), b);
          } },
        { "Widened rounded dashed", [](ID2D1RenderTarget* t, ID2D1Brush* b, ID2D1StrokeStyle*) {
              wind::ComPtr<ID2D1Factory> f;
              t->GetFactory(&f);
              wind::ComPtr<ID2D1RoundedRectangleGeometry> rr;
              f->CreateRoundedRectangleGeometry(
                  D2D1::RoundedRect(D2D1::RectF(43.2f, 18.4f, 67.1f, 180.5f), 6.0f, 6.0f), &rr);
              wind::ComPtr<ID2D1PathGeometry> g;
              f->CreatePathGeometry(&g);
              wind::ComPtr<ID2D1GeometrySink> sink;
              g->Open(&sink);
              sink->SetFillMode(D2D1_FILL_MODE_WINDING);
              rr->Widen(9.0f, s_dashed.Get(), nullptr, D2D1_DEFAULT_FLATTENING_TOLERANCE, sink.Get());
              sink->Close();
              t->FillGeometry(g.Get(), b);
          } },
    };
    std::vector<Probe> all(std::begin(probes), std::end(probes));
    all.insert(all.end(), std::begin(extra), std::end(extra));

    const D2D1_RECT_F clip = D2D1::RectF(10.0f, 57.0f, 190.0f, 150.0f);
    for (const Probe& probe : all) {
        full.target->BeginDraw();
        full.target->Clear(D2D1::ColorF(0, 0, 0, 0));
        probe.draw(full.target.Get(), brushFull.Get(), round.Get());
        full.target->EndDraw();
        clipped.target->BeginDraw();
        clipped.target->Clear(D2D1::ColorF(0, 0, 0, 0));
        clipped.target->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
        probe.draw(clipped.target.Get(), brushClip.Get(), round.Get());
        clipped.target->PopAxisAlignedClip();
        clipped.target->EndDraw();
        std::vector<uint8_t> a;
        std::vector<uint8_t> b;
        if (!ReadPixels(full, kW, kH, a) || !ReadPixels(clipped, kW, kH, b)) {
            return;
        }
        int worst = 0;
        size_t count = 0;
        for (UINT y = 57; y < 150; ++y) {
            for (UINT x = 10; x < 190; ++x) {
                const size_t i = (static_cast<size_t>(y) * kW + x) * 4;
                int m = 0;
                for (size_t c = 0; c < 4; ++c) {
                    m = std::max(m, std::abs(static_cast<int>(a[i + c]) - static_cast<int>(b[i + c])));
                }
                worst = std::max(worst, m);
                count += (m > 2) ? 1u : 0u;
            }
        }
        std::printf("         clip probe %-22s worst delta %3d over %zu px\n", probe.name, worst, count);
    }
}

// ----------------------------------------------------------------------------
// Optional visual check: `wind_fuzz_test --render <file.png>` draws pressure
// pen / highlighter / eraser strokes over white and saves them for review.
// ----------------------------------------------------------------------------

bool SavePngOverWhite(const std::wstring& path, const std::vector<uint8_t>& bgra, UINT w, UINT h)
{
    std::vector<uint8_t> flat(bgra.size());
    for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
        const unsigned inv = 255u - bgra[i + 3]; // premultiplied: color + white * (1 - a)
        for (size_t c = 0; c < 3; ++c) {
            flat[i + c] = static_cast<uint8_t>(std::min(255u, bgra[i + c] + inv));
        }
        flat[i + 3] = 255;
    }
    wind::ComPtr<IWICImagingFactory> wic;
    REQUIRE(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))));
    wind::ComPtr<IWICStream> stream;
    REQUIRE(SUCCEEDED(wic->CreateStream(&stream)));
    REQUIRE(SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)));
    wind::ComPtr<IWICBitmapEncoder> encoder;
    REQUIRE(SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)));
    REQUIRE(SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)));
    wind::ComPtr<IWICBitmapFrameEncode> frame;
    REQUIRE(SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)));
    REQUIRE(SUCCEEDED(frame->Initialize(nullptr)));
    REQUIRE(SUCCEEDED(frame->SetSize(w, h)));
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    REQUIRE(SUCCEEDED(frame->SetPixelFormat(&format)));
    REQUIRE(SUCCEEDED(frame->WritePixels(h, w * 4, static_cast<UINT>(flat.size()), flat.data())));
    REQUIRE(SUCCEEDED(frame->Commit()));
    REQUIRE(SUCCEEDED(encoder->Commit()));
    return true;
}

bool RenderShowcase(wind::GraphicsDevice& graphics, const std::wstring& path)
{
    constexpr UINT kW = 900;
    constexpr UINT kH = 420;
    InkSurface surface;
    REQUIRE(CreateInkSurface(graphics, kW, kH, surface));
    ClearSurface(surface);
    ID2D1Factory1* factory = graphics.GetD2DFactory();

    wind::StrokeEngine engine;
    engine.ResetSession(kW, kH, 1.5f);
    wind::AppConfig cfg = wind::AppConfig::Default();
    cfg.penPressureEnabled = true;
    engine.SetConfig(cfg);

    const auto wave = [&](wind::ToolType tool, wind::BrushSize size, int color, float y, float amp, float turns,
                          bool flushEachSample) {
        engine.SetTool(tool);
        engine.SetBrushSize(size);
        engine.SetColorIndex(color);
        constexpr int kSamples = 220;
        for (int i = 0; i <= kSamples; ++i) {
            const float t = static_cast<float>(i) / kSamples;
            const D2D1_POINT_2F p = D2D1::Point2F(40.0f + t * (kW - 80.0f),
                                                  y + amp * std::sin(t * turns * 6.2832f));
            const float pressure = 0.5f + 0.5f * std::sin(t * 9.0f); // swells and tapers
            if (i == 0) {
                engine.BeginStroke(p, false, pressure);
            } else if (i == kSamples) {
                engine.EndStroke(p, false, pressure);
            } else {
                engine.AddStrokePoint(p, false, pressure);
            }
            if (flushEachSample) {
                engine.FlushToInkTarget(factory, surface.target.Get()); // live incremental path
            }
        }
        engine.FlushToInkTarget(factory, surface.target.Get());
    };
    wave(wind::ToolType::Pen, wind::BrushSize::Small, 1, 60.0f, 25.0f, 3.0f, true);
    wave(wind::ToolType::Pen, wind::BrushSize::Large, 0, 140.0f, 35.0f, 1.5f, true);
    wave(wind::ToolType::Highlighter, wind::BrushSize::Large, 2, 260.0f, 120.0f, 2.5f, false); // self-crossing
    wave(wind::ToolType::Eraser, wind::BrushSize::Small, 0, 210.0f, 150.0f, 0.5f, true);

    std::vector<uint8_t> pixels;
    REQUIRE(ReadPixels(surface, kW, kH, pixels));
    REQUIRE(SavePngOverWhite(path, pixels, kW, kH));
    engine.ClearDeviceResources();
    return true;
}

// ----------------------------------------------------------------------------
// 3. Whole-stroke erase cost on a heavy drawing
// ----------------------------------------------------------------------------

double MillisSince(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// Adds one 250-sample stroke: a tight random-walk scribble (worst case for
// self-overlap) or a smooth handwriting-like curve.
void AddBenchStroke(wind::StrokeEngine& engine, Rng& rng, UINT w, UINT h, bool scribble, bool pressure)
{
    D2D1_POINT_2F p = D2D1::Point2F(rng.Float(50.0f, w - 50.0f), rng.Float(50.0f, h - 50.0f));
    float heading = rng.Float(0.0f, 6.28f);
    engine.BeginStroke(p, false, pressure ? 0.5f : -1.0f);
    for (int i = 0; i < 250; ++i) {
        if (scribble) {
            p.x += rng.Float(-9.0f, 9.0f);
            p.y += rng.Float(-9.0f, 9.0f);
        } else {
            heading += rng.Float(-0.35f, 0.35f);
            p.x += 4.0f * std::cos(heading);
            p.y += 4.0f * std::sin(heading);
        }
        p.x = std::clamp(p.x, 0.0f, static_cast<float>(w));
        p.y = std::clamp(p.y, 0.0f, static_cast<float>(h));
        engine.AddStrokePoint(p, false, pressure ? rng.Float(0.2f, 1.0f) : -1.0f);
    }
    engine.EndStroke(p, false, pressure ? 0.5f : -1.0f);
}

bool BenchmarkReplayKinds(wind::GraphicsDevice& graphics, Rng& rng)
{
    constexpr UINT kW = 2560;
    constexpr UINT kH = 1440;
    InkSurface surface;
    REQUIRE(CreateInkSurface(graphics, kW, kH, surface));
    ID2D1Factory1* factory = graphics.GetD2DFactory();

    struct Kind {
        const char* name;
        wind::ToolType tool;
        bool pressure;
        bool scribble;
    };
    const Kind kinds[] = {
        { "pen, pressure, curve", wind::ToolType::Pen, true, false },
        { "pen, pressure, scribble", wind::ToolType::Pen, true, true },
        { "pen, mouse, curve", wind::ToolType::Pen, false, false },
        { "pen, mouse, scribble", wind::ToolType::Pen, false, true },
        { "highlighter, pressure, curve", wind::ToolType::Highlighter, true, false },
        { "highlighter, mouse, scribble", wind::ToolType::Highlighter, false, true },
    };
    constexpr int kStrokes = 50;
    for (const Kind& kind : kinds) {
        wind::StrokeEngine engine;
        engine.ResetSession(kW, kH, 1.5f);
        wind::AppConfig cfg = wind::AppConfig::Default();
        cfg.penPressureEnabled = kind.pressure;
        engine.SetConfig(cfg);
        engine.SetTool(kind.tool);
        for (int s = 0; s < kStrokes; ++s) {
            AddBenchStroke(engine, rng, kW, kH, kind.scribble, kind.pressure);
            engine.FlushToInkTarget(factory, surface.target.Get());
        }
        const auto t0 = std::chrono::steady_clock::now();
        engine.ClearDeviceResources();
        engine.FlushToInkTarget(factory, surface.target.Get());
        const double ms = MillisSince(t0);
        std::printf("         replay %-30s %7.2f ms per stroke\n", kind.name, ms / kStrokes);
        engine.ClearDeviceResources();
    }
    return true;
}

bool BenchmarkErase(wind::GraphicsDevice& graphics, Rng& rng)
{
    constexpr UINT kW = 2560;
    constexpr UINT kH = 1440;
    InkSurface surface;
    REQUIRE(CreateInkSurface(graphics, kW, kH, surface));
    ID2D1Factory1* factory = graphics.GetD2DFactory();

    wind::StrokeEngine engine;
    engine.ResetSession(kW, kH, 1.5f);
    wind::AppConfig cfg = wind::AppConfig::Default();
    cfg.penPressureEnabled = true;
    engine.SetConfig(cfg);
    engine.SetTool(wind::ToolType::Pen);

    // 400 pressure strokes of ~250 points each: a dense annotation session.
    constexpr int kStrokes = 400;
    for (int s = 0; s < kStrokes; ++s) {
        D2D1_POINT_2F p = D2D1::Point2F(rng.Float(50.0f, kW - 50.0f), rng.Float(50.0f, kH - 50.0f));
        engine.BeginStroke(p, false, 0.5f);
        for (int i = 0; i < 250; ++i) {
            p.x = std::clamp(p.x + rng.Float(-9.0f, 9.0f), 0.0f, static_cast<float>(kW));
            p.y = std::clamp(p.y + rng.Float(-9.0f, 9.0f), 0.0f, static_cast<float>(kH));
            engine.AddStrokePoint(p, false, rng.Float(0.2f, 1.0f));
        }
        engine.EndStroke(p, false, 0.5f);
        engine.FlushToInkTarget(factory, surface.target.Get());
    }

    auto t0 = std::chrono::steady_clock::now();
    engine.ClearDeviceResources();
    engine.FlushToInkTarget(factory, surface.target.Get());
    const double fullMs = MillisSince(t0);

    // Whole-stroke eraser swipes, one frame (flush) per pointer sample.
    cfg.eraserWholeStroke = true;
    engine.SetConfig(cfg);
    engine.SetTool(wind::ToolType::Eraser);
    double worstFrameMs = 0.0;
    double totalMs = 0.0;
    int frames = 0;
    size_t fullFrames = 0;
    for (int swipe = 0; swipe < 6; ++swipe) {
        D2D1_POINT_2F p = D2D1::Point2F(rng.Float(100.0f, kW - 100.0f), rng.Float(100.0f, kH - 100.0f));
        engine.BeginStroke(p, false);
        for (int i = 0; i < 40; ++i) {
            p.x += rng.Float(-12.0f, 12.0f);
            p.y += rng.Float(-12.0f, 12.0f);
            t0 = std::chrono::steady_clock::now();
            engine.AddStrokePoint(p, false);
            const wind::DirtyUpdate u = engine.FlushToInkTarget(factory, surface.target.Get());
            const double ms = MillisSince(t0);
            worstFrameMs = std::max(worstFrameMs, ms);
            totalMs += ms;
            ++frames;
            fullFrames += u.fullRedraw ? 1u : 0u;
        }
        engine.EndStroke(p, false);
        engine.FlushToInkTarget(factory, surface.target.Get());
    }

    t0 = std::chrono::steady_clock::now();
    engine.Undo(factory, surface.target.Get());
    engine.FlushToInkTarget(factory, surface.target.Get());
    const double undoMs = MillisSince(t0);

    std::printf("         heavy drawing: %d strokes, %zu left after erasing\n", kStrokes, engine.GetStrokeCount());
    std::printf("         full replay (old per-erase cost): %.1f ms\n", fullMs);
    std::printf("         erase frames: avg %.2f ms, worst %.2f ms, %zu full-screen redraws of %d\n",
                frames > 0 ? totalMs / frames : 0.0, worstFrameMs, fullFrames, frames);
    std::printf("         undo of an erase swipe: %.2f ms\n", undoMs);
    CHECK(fullFrames == 0); // erasing must never force a full-screen present
    engine.ClearDeviceResources();
    return true;
}

// ----------------------------------------------------------------------------
// 4. Lasso loop / group drag frame cost and drag overlay parity
// ----------------------------------------------------------------------------

struct FrameStats {
    int frames = 0;
    int frozen = 0; // pointer moved but nothing was queued for presentation
    double totalMs = 0.0;
    double worstMs = 0.0;

    void Add(double ms)
    {
        ++frames;
        totalMs += ms;
        worstMs = std::max(worstMs, ms);
    }
    double Average() const { return frames > 0 ? totalMs / frames : 0.0; }
};

// Feeds `samples` pointer samples, presenting a frame (flush + compose) every
// `samplesPerFrame` samples like a 1 kHz mouse on a ~120 Hz display. Once the
// pointer has left the click radius, every frame must have something queued.
FrameStats DriveFrames(ID2D1Factory1* factory, wind::StrokeEngine& engine, InkSurface& ink, InkSurface& frame,
                       const std::vector<D2D1_POINT_2F>& samples, int samplesPerFrame, bool alt, float clickRadius)
{
    FrameStats stats;
    const D2D1_COLOR_F backdrop = D2D1::ColorF(0.2f, 0.25f, 0.3f, 1.0f);
    engine.BeginStroke(samples.front(), false, -1.0f, alt);
    float travel = 0.0f;
    for (size_t i = 1; i < samples.size(); ++i) {
        engine.AddStrokePoint(samples[i], false);
        travel = std::max(travel, std::hypot(samples[i].x - samples[0].x, samples[i].y - samples[0].y));
        if (i % static_cast<size_t>(samplesPerFrame) != 0 && i + 1 != samples.size()) {
            continue;
        }
        stats.frozen += (engine.HasPendingUpdate() || travel < clickRadius + 0.01f) ? 0 : 1;
        const auto t0 = std::chrono::steady_clock::now();
        const wind::DirtyUpdate u = engine.FlushToInkTarget(factory, ink.target.Get());
        ComposeFrame(factory, engine, ink, frame, u, backdrop);
        stats.Add(MillisSince(t0));
    }
    return stats;
}

// A long self-intersecting loop: a wobbling rose curve sampled ~1 px apart,
// i.e. what a fast hand produces with a 1 kHz mouse.
std::vector<D2D1_POINT_2F> ComplexLassoPath(UINT w, UINT h, Rng& rng)
{
    std::vector<D2D1_POINT_2F> path;
    const float cx = w * 0.5f;
    const float cy = h * 0.5f;
    const float radius = std::min(w, h) * 0.42f;
    D2D1_POINT_2F last = D2D1::Point2F(cx + radius, cy);
    path.push_back(last);
    for (float t = 0.0f; t < 6.2832f; t += 0.00025f) {
        const float r = radius * (0.55f + 0.45f * std::cos(5.0f * t));
        const D2D1_POINT_2F p = D2D1::Point2F(cx + r * std::cos(t) + rng.Float(-0.6f, 0.6f),
                                              cy + r * std::sin(t) + rng.Float(-0.6f, 0.6f));
        if (std::hypot(p.x - last.x, p.y - last.y) >= 1.0f) {
            path.push_back(p);
            last = p;
        }
    }
    return path;
}

bool BenchmarkLassoAndDrag(wind::GraphicsDevice& graphics, Rng& rng)
{
    constexpr UINT kW = 2560;
    constexpr UINT kH = 1440;
    InkSurface ink;
    InkSurface frame;
    REQUIRE(CreateInkSurface(graphics, kW, kH, ink));
    REQUIRE(CreateInkSurface(graphics, kW, kH, frame));
    ID2D1Factory1* factory = graphics.GetD2DFactory();

    constexpr float kDpi = 1.5f;
    constexpr float kClickRadius = 6.0f * kDpi; // StrokeEngine's click-vs-drag travel
    wind::StrokeEngine engine;
    engine.ResetSession(kW, kH, kDpi);
    wind::AppConfig cfg = wind::AppConfig::Default();
    cfg.penPressureEnabled = true;
    engine.SetConfig(cfg);
    engine.SetTool(wind::ToolType::Pen);
    constexpr int kStrokes = 300;
    for (int s = 0; s < kStrokes; ++s) {
        AddBenchStroke(engine, rng, kW, kH, s % 2 == 0, true);
        engine.FlushToInkTarget(factory, ink.target.Get());
    }
    engine.SetTool(wind::ToolType::Lasso);
    engine.FlushToInkTarget(factory, ink.target.Get());

    const std::vector<D2D1_POINT_2F> loop = ComplexLassoPath(kW, kH, rng);
    const FrameStats lasso = DriveFrames(factory, engine, ink, frame, loop, 8, false, kClickRadius);
    auto t0 = std::chrono::steady_clock::now();
    engine.EndStroke(loop.back(), false);
    const double releaseMs = MillisSince(t0);
    engine.FlushToInkTarget(factory, ink.target.Get());
    std::printf("         lasso loop (%zu samples, self-intersecting): %d frames, avg %.2f ms, worst %.2f ms, "
                "%d frozen\n",
                loop.size(), lasso.frames, lasso.Average(), lasso.worstMs, lasso.frozen);
    std::printf("         lasso release hit test over %d strokes: %.2f ms (%zu selected)\n", kStrokes, releaseMs,
                engine.GetSelectedCount());
    CHECK(lasso.frozen == 0);
    CHECK(engine.HasSelection());

    CHECK(engine.SelectAll());
    engine.FlushToInkTarget(factory, ink.target.Get());
    for (const bool clone : { false, true }) {
        std::vector<D2D1_POINT_2F> drag;
        const D2D1_POINT_2F start = D2D1::Point2F(kW * 0.5f, kH * 0.5f);
        for (int i = 0; i <= 600; ++i) {
            const float t = static_cast<float>(i) / 600.0f;
            drag.push_back(D2D1::Point2F(start.x + 300.0f * std::sin(t * 6.2832f), start.y + 400.0f * t));
        }
        const FrameStats stats = DriveFrames(factory, engine, ink, frame, drag, 4, clone, kClickRadius);
        engine.CancelActiveStroke();
        engine.FlushToInkTarget(factory, ink.target.Get());
        std::printf("         %s drag of %zu strokes: %d frames, avg %.2f ms, worst %.2f ms, %d frozen\n",
                    clone ? "clone" : "move ", engine.GetSelectedCount(), stats.frames, stats.Average(),
                    stats.worstMs, stats.frozen);
        CHECK(stats.frozen == 0);
    }

    // Scale 1,200 mixed strokes across 150 frames (600 mouse samples: stretch + shrink).
    engine.SetTool(wind::ToolType::Pen);
    for (int s = kStrokes; s < 1200; ++s) {
        AddBenchStroke(engine, rng, kW, kH, s % 2 == 0, s % 3 == 0);
        if ((s & 31) == 31) {
            engine.FlushToInkTarget(factory, ink.target.Get());
        }
    }
    engine.FlushToInkTarget(factory, ink.target.Get());
    engine.SetTool(wind::ToolType::Lasso);
    CHECK(engine.SelectAll());
    CHECK(engine.GetSelectedCount() == 1200);
    engine.FlushToInkTarget(factory, ink.target.Get());
    const D2D1_RECT_F benchBox = engine.GetSelectionBox();
    std::vector<D2D1_POINT_2F> scaleDrag;
    const D2D1_POINT_2F br = D2D1::Point2F(benchBox.right, benchBox.bottom);
    scaleDrag.push_back(br);
    for (int i = 1; i <= 600; ++i) {
        const float t = static_cast<float>(i) / 600.0f;
        scaleDrag.push_back(D2D1::Point2F(br.x - 120.0f * std::sin(t * 6.2832f), br.y - 180.0f * t));
    }
    const FrameStats scaleStats = DriveFrames(factory, engine, ink, frame, scaleDrag, 4, false, kClickRadius);
    auto releaseStart = std::chrono::steady_clock::now();
    engine.EndStroke(scaleDrag.back(), false);
    engine.FlushToInkTarget(factory, ink.target.Get());
    const double commitMs = MillisSince(releaseStart);
    std::printf("         scale drag of %zu strokes: %d frames, avg %.2f ms, worst %.2f ms, commit %.2f ms, "
                "%d frozen\n",
                engine.GetSelectedCount(), scaleStats.frames, scaleStats.Average(), scaleStats.worstMs, commitMs,
                scaleStats.frozen);
    CHECK(scaleStats.frozen == 0);
    CHECK(engine.GetSelectedCount() == 1200);
    engine.ClearDeviceResources();
    return true;
}

struct ParityStats {
    size_t checks = 0;
    int worstDelta = 0;
    size_t worstPixels = 0;
};

// The dragged group must look like the committed result: a frame at the
// final drag position equals the frame right after the drop. Selecting every
// stroke keeps Z-order identical on both sides of the drop.
bool CheckDragOverlayParity(wind::GraphicsDevice& graphics, Rng& rng, int round, ParityStats& stats)
{
    constexpr UINT kW = 640;
    constexpr UINT kH = 420;
    InkSurface ink;
    InkSurface during;
    InkSurface after;
    REQUIRE(CreateInkSurface(graphics, kW, kH, ink));
    REQUIRE(CreateInkSurface(graphics, kW, kH, during));
    REQUIRE(CreateInkSurface(graphics, kW, kH, after));
    ID2D1Factory1* factory = graphics.GetD2DFactory();
    g_round = round;

    wind::StrokeEngine engine;
    engine.ResetSession(kW, kH, rng.Pick(std::vector<float>{ 1.0f, 1.25f, 1.5f, 2.0f }));
    wind::AppConfig cfg = wind::AppConfig::Default();
    cfg.penPressureEnabled = rng.Chance(0.5);
    cfg.shapeFilled = rng.Chance(0.5);
    cfg.shapeDashed = rng.Chance(0.4);
    cfg.smoothingEnabled = rng.Chance(0.7);
    engine.SetConfig(cfg);
    ClearSurface(ink);
    const int strokes = rng.Int(1, 12);
    for (int s = 0; s < strokes; ++s) {
        const wind::ToolType tool = rng.Pick(std::vector<wind::ToolType>{
            wind::ToolType::Pen, wind::ToolType::Highlighter, wind::ToolType::Line, wind::ToolType::Arrow,
            wind::ToolType::Rectangle, wind::ToolType::Ellipse });
        engine.SetTool(tool);
        engine.SetColorIndex(rng.Int(0, 5));
        engine.SetBrushSize(static_cast<wind::BrushSize>(rng.Int(0, 2)));
        D2D1_POINT_2F p = D2D1::Point2F(rng.Float(40.0f, kW - 40.0f), rng.Float(40.0f, kH - 40.0f));
        engine.BeginStroke(p, false, rng.Float(0.1f, 1.0f));
        for (int i = rng.Int(1, 40); i > 0; --i) {
            p.x = std::clamp(p.x + rng.Float(-25.0f, 25.0f), 0.0f, static_cast<float>(kW));
            p.y = std::clamp(p.y + rng.Float(-25.0f, 25.0f), 0.0f, static_cast<float>(kH));
            engine.AddStrokePoint(p, false, rng.Float(0.1f, 1.0f));
        }
        engine.EndStroke(p, false, rng.Float(0.1f, 1.0f));
        engine.FlushToInkTarget(factory, ink.target.Get());
    }
    engine.SetTool(wind::ToolType::Lasso);
    REQUIRE(engine.SelectAll());
    // Both sides of the comparison start from a full replay, so incremental
    // joins and region-replay clip fringes cannot mask or fake a difference.
    engine.ClearDeviceResources();
    engine.FlushToInkTarget(factory, ink.target.Get());

    const bool clone = rng.Chance(0.5);
    const auto isMoveStart = [&](D2D1_POINT_2F p) {
        return engine.IsPointInSelection(p) && engine.HitTestSelectionHandle(p) == wind::SelectionHandle::None;
    };
    D2D1_POINT_2F start{};
    for (int i = 0; i < 400 && !isMoveStart(start); ++i) {
        start = D2D1::Point2F(rng.Float(0.0f, kW), rng.Float(0.0f, kH));
    }
    if (!isMoveStart(start)) {
        return true; // a sliver of a selection random probing missed: nothing to drag
    }
    const D2D1_POINT_2F end = D2D1::Point2F(start.x + rng.Float(-120.0f, 120.0f), start.y + rng.Float(-90.0f, 90.0f));
    const D2D1_COLOR_F backdrop = D2D1::ColorF(0.35f, 0.4f, 0.45f, 1.0f);
    const wind::DirtyUpdate fullFrame{ true, true, {} };

    engine.BeginStroke(start, false, -1.0f, clone);
    const int steps = rng.Int(2, 8);
    for (int i = 1; i <= steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        engine.AddStrokePoint(D2D1::Point2F(start.x + (end.x - start.x) * t, start.y + (end.y - start.y) * t), false);
        REQUIRE(ComposeFrame(factory, engine, ink, during, engine.FlushToInkTarget(factory, ink.target.Get()),
                             backdrop));
        if (rng.Chance(0.15)) {
            engine.ClearDeviceResources(); // device loss mid-drag: the group cache must rebuild
        }
    }
    engine.FlushToInkTarget(factory, ink.target.Get());
    REQUIRE(ComposeFrame(factory, engine, ink, during, fullFrame, backdrop));
    engine.EndStroke(end, false);
    engine.ClearDeviceResources();
    engine.FlushToInkTarget(factory, ink.target.Get());
    REQUIRE(ComposeFrame(factory, engine, ink, after, fullFrame, backdrop));

    std::vector<uint8_t> a;
    std::vector<uint8_t> b;
    REQUIRE(ReadPixels(during, kW, kH, a));
    REQUIRE(ReadPixels(after, kW, kH, b));
    // Measured, cached and direct group drawing alike: mostly 0-2. A stroke
    // drawn through a translation and the same stroke with translated points
    // can snap a few edge pixels differently (rarely up to ~40/255 on a few
    // px). Ink dropped across the canvas edge is clipped by the ink target
    // there, re-rasterizing its fringe within ~2 px of that edge (the effect
    // WithinClipFringeTolerance() describes), while the cached group was
    // rendered unclipped. A missing, doubled or misplaced stroke differs on
    // hundreds of pixels.
    constexpr UINT kEdgeFringe = 3;
    size_t differing = 0;
    int interiorDelta = 0;
    for (size_t i = 0; i + 3 < a.size(); i += 4) {
        int m = 0;
        for (size_t c = 0; c < 4; ++c) {
            m = std::max(m, std::abs(static_cast<int>(a[i + c]) - static_cast<int>(b[i + c])));
        }
        const UINT x = static_cast<UINT>((i / 4) % kW);
        const UINT y = static_cast<UINT>((i / 4) / kW);
        const bool nearEdge = x < kEdgeFringe || y < kEdgeFringe || x >= kW - kEdgeFringe || y >= kH - kEdgeFringe;
        differing += (m > 2) ? 1u : 0u;
        interiorDelta = nearEdge ? interiorDelta : std::max(interiorDelta, m);
    }
    stats.checks += 1;
    stats.worstDelta = std::max(stats.worstDelta, interiorDelta);
    stats.worstPixels = std::max(stats.worstPixels, differing);
    const bool ok = interiorDelta <= 64 && differing <= 16;
    if (!ok) {
        std::fprintf(stderr, "  %s drag overlay != dropped result (%zu px differ, max delta %d off the edge)\n",
                     clone ? "clone" : "move", differing, interiorDelta);
    }
    engine.ClearDeviceResources();
    return CHECK(ok);
}

bool BenchmarkFreehandAndHighlighter(wind::GraphicsDevice& graphics)
{
    constexpr UINT kW = 1920;
    constexpr UINT kH = 1080;
    constexpr float kDpi = 1.5f;
    InkSurface ink;
    InkSurface frame;
    InkSurface fullFrameRef;
    REQUIRE(CreateInkSurface(graphics, kW, kH, ink));
    REQUIRE(CreateInkSurface(graphics, kW, kH, frame));
    REQUIRE(CreateInkSurface(graphics, kW, kH, fullFrameRef));
    ID2D1Factory1* factory = graphics.GetD2DFactory();
    const D2D1_COLOR_F backdrop = D2D1::ColorF(0.2f, 0.25f, 0.3f, 1.0f);
    const wind::DirtyUpdate fullUpdate{ true, true, {} };

    // 1. Smoothed Pen & Highlighter with 1-px mouse steps must never freeze a frame.
    std::vector<D2D1_POINT_2F> slowCurve;
    slowCurve.reserve(120);
    for (int i = 0; i < 120; ++i) {
        const float t = static_cast<float>(i);
        slowCurve.push_back(D2D1::Point2F(200.0f + t, 300.0f + 18.0f * std::sin(t * 0.08f)));
    }
    for (wind::ToolType tool : { wind::ToolType::Pen, wind::ToolType::Highlighter }) {
        wind::StrokeEngine engine;
        engine.ResetSession(kW, kH, kDpi);
        wind::AppConfig cfg = wind::AppConfig::Default();
        cfg.smoothingEnabled = true;
        cfg.smoothingStrength = 0.50f;
        engine.SetConfig(cfg);
        engine.SetTool(tool);
        REQUIRE(ComposeFrame(factory, engine, ink, frame, fullUpdate, backdrop));
        const FrameStats st = DriveFrames(factory, engine, ink, frame, slowCurve, 1, false, 0.0f);
        CHECK(st.frozen == 0);
        // Incremental clipped frame with provisional tip must match an unclipped full frame.
        REQUIRE(ComposeFrame(factory, engine, ink, fullFrameRef, fullUpdate, backdrop));
        std::vector<uint8_t> incPx;
        std::vector<uint8_t> refPx;
        REQUIRE(ReadPixels(frame, kW, kH, incPx));
        REQUIRE(ReadPixels(fullFrameRef, kW, kH, refPx));
        int maxDelta = 0;
        for (size_t i = 0; i < incPx.size(); ++i) {
            maxDelta = std::max(maxDelta, std::abs(static_cast<int>(incPx[i]) - static_cast<int>(refPx[i])));
        }
        CHECK(maxDelta <= 2);
        engine.EndStroke(slowCurve.back(), false);
        engine.FlushToInkTarget(factory, ink.target.Get());
        engine.ClearDeviceResources();
    }

    // 2. 5000-point live Highlighter: clipped local geometry stays fast and matches unclipped.
    {
        wind::StrokeEngine engine;
        engine.ResetSession(kW, kH, 1.0f);
        wind::AppConfig cfg = wind::AppConfig::Default();
        cfg.smoothingEnabled = false;
        engine.SetConfig(cfg);
        engine.SetTool(wind::ToolType::Highlighter);
        const auto ptAt = [](int i) {
            const float t = static_cast<float>(i) * 0.015f;
            return D2D1::Point2F(960.0f + (180.0f + 0.12f * static_cast<float>(i)) * std::cos(t),
                                 540.0f + (120.0f + 0.07f * static_cast<float>(i)) * std::sin(t));
        };
        engine.BeginStroke(ptAt(0), false);
        for (int i = 1; i < 4950; ++i) {
            engine.AddStrokePoint(ptAt(i), false);
        }
        (void)engine.FlushToInkTarget(factory, ink.target.Get());
        REQUIRE(ComposeFrame(factory, engine, ink, frame, fullUpdate, backdrop));
        FrameStats hlStats;
        for (int i = 4950; i < 5000; ++i) {
            engine.AddStrokePoint(ptAt(i), false);
            const auto t0 = std::chrono::steady_clock::now();
            const wind::DirtyUpdate u = engine.FlushToInkTarget(factory, ink.target.Get());
            REQUIRE(ComposeFrame(factory, engine, ink, frame, u, backdrop));
            hlStats.Add(MillisSince(t0));
        }
        std::printf("         5000-pt Highlighter: %d frames, avg %.2f ms, worst %.2f ms\n",
                    hlStats.frames, hlStats.Average(), hlStats.worstMs);
        CHECK(hlStats.Average() < 4.0);
        // Verify pixel parity between clipped local draw and full unclipped draw on the 5000-pt stroke.
        REQUIRE(ComposeFrame(factory, engine, ink, fullFrameRef, fullUpdate, backdrop));
        std::vector<uint8_t> incPx;
        std::vector<uint8_t> refPx;
        REQUIRE(ReadPixels(frame, kW, kH, incPx));
        REQUIRE(ReadPixels(fullFrameRef, kW, kH, refPx));
        const PixelDiff hlDiff = Compare(incPx, refPx);
        std::printf("         5000-pt Highlighter clipped parity: %zu px > 2, max delta %d\n",
                    hlDiff.anyDiffs, hlDiff.maxDelta);
        CHECK(hlDiff.maxDelta <= 12 && hlDiff.anyDiffs <= 16);
        engine.ClearDeviceResources();
    }

    // 3. Smoothed, pressure-enabled, self-overlapping figure-8 Highlighter:
    //    exercises multiple disjoint clipped runs + opacity layer + provisional tip.
    {
        wind::StrokeEngine engine;
        engine.ResetSession(kW, kH, kDpi);
        wind::AppConfig cfg = wind::AppConfig::Default();
        cfg.smoothingEnabled = true;
        cfg.smoothingStrength = 0.50f;
        cfg.stylusSmoothingEnabled = true;
        cfg.stylusSmoothingStrength = 0.50f;
        cfg.penPressureEnabled = true;
        engine.SetConfig(cfg);
        engine.SetTool(wind::ToolType::Highlighter);
        REQUIRE(ComposeFrame(factory, engine, ink, frame, fullUpdate, backdrop));

        const auto fig8 = [](int i) {
            const float t = static_cast<float>(i) * 0.04f;
            return D2D1::Point2F(600.0f + 160.0f * std::sin(t), 420.0f + 95.0f * std::sin(2.0f * t));
        };
        engine.BeginStroke(fig8(0), false, 0.35f, false, /*isStylus=*/true);
        REQUIRE(ComposeFrame(factory, engine, ink, frame, engine.FlushToInkTarget(factory, ink.target.Get()), backdrop));
        for (int i = 1; i <= 260; ++i) {
            const float p = 0.3f + 0.6f * std::fabs(std::sin(static_cast<float>(i) * 0.07f));
            engine.AddStrokePoint(fig8(i), false, p);
            const wind::DirtyUpdate u = engine.FlushToInkTarget(factory, ink.target.Get());
            REQUIRE(ComposeFrame(factory, engine, ink, frame, u, backdrop));
        }
        // Add a sub-spacing step so a live provisional tip is active during parity check.
        const D2D1_POINT_2F tailTip = D2D1::Point2F(fig8(260).x + 1.5f, fig8(260).y + 0.8f);
        engine.AddStrokePoint(tailTip, false, 0.72f);
        REQUIRE(ComposeFrame(factory, engine, ink, frame, engine.FlushToInkTarget(factory, ink.target.Get()), backdrop));
        REQUIRE(ComposeFrame(factory, engine, ink, fullFrameRef, fullUpdate, backdrop));
        std::vector<uint8_t> incPx;
        std::vector<uint8_t> refPx;
        REQUIRE(ReadPixels(frame, kW, kH, incPx));
        REQUIRE(ReadPixels(fullFrameRef, kW, kH, refPx));
        const PixelDiff figDiff = Compare(incPx, refPx);
        std::printf("         Figure-8 pressure Highlighter parity: %zu px > 2, max delta %d\n",
                    figDiff.anyDiffs, figDiff.maxDelta);
        CHECK(figDiff.maxDelta <= 24 && figDiff.anyDiffs <= 32);

        // Toggle Shift on -> off while a provisional tip exists, then EndStroke and verify clean commit.
        engine.AddStrokePoint(D2D1::Point2F(tailTip.x + 25.0f, tailTip.y + 10.0f), true, 0.75f);
        REQUIRE(ComposeFrame(factory, engine, ink, frame, engine.FlushToInkTarget(factory, ink.target.Get()), backdrop));
        engine.AddStrokePoint(D2D1::Point2F(tailTip.x + 26.0f, tailTip.y + 10.5f), false, 0.75f);
        REQUIRE(ComposeFrame(factory, engine, ink, frame, engine.FlushToInkTarget(factory, ink.target.Get()), backdrop));
        engine.EndStroke(D2D1::Point2F(tailTip.x + 26.0f, tailTip.y + 10.5f), false, 0.75f);
        REQUIRE(ComposeFrame(factory, engine, ink, frame, engine.FlushToInkTarget(factory, ink.target.Get()), backdrop));
        REQUIRE(ComposeFrame(factory, engine, ink, fullFrameRef, fullUpdate, backdrop));
        REQUIRE(ReadPixels(frame, kW, kH, incPx));
        REQUIRE(ReadPixels(fullFrameRef, kW, kH, refPx));
        const PixelDiff endDiff = Compare(incPx, refPx);
        CHECK(endDiff.maxDelta <= 24 && endDiff.anyDiffs <= 32);

        // Cancel a Pen stroke with an active provisional tip: no ghost must remain.
        engine.SetTool(wind::ToolType::Pen);
        engine.BeginStroke(D2D1::Point2F(150.0f, 150.0f), false);
        REQUIRE(ComposeFrame(factory, engine, ink, frame, engine.FlushToInkTarget(factory, ink.target.Get()), backdrop));
        engine.AddStrokePoint(D2D1::Point2F(152.0f, 151.0f), false);
        REQUIRE(ComposeFrame(factory, engine, ink, frame, engine.FlushToInkTarget(factory, ink.target.Get()), backdrop));
        engine.CancelActiveStroke();
        REQUIRE(ComposeFrame(factory, engine, ink, frame, engine.FlushToInkTarget(factory, ink.target.Get()), backdrop));
        REQUIRE(ComposeFrame(factory, engine, ink, fullFrameRef, fullUpdate, backdrop));
        REQUIRE(ReadPixels(frame, kW, kH, incPx));
        REQUIRE(ReadPixels(fullFrameRef, kW, kH, refPx));
        const PixelDiff cancelDiff = Compare(incPx, refPx);
        CHECK(cancelDiff.maxDelta <= 2 && cancelDiff.anyDiffs == 0);
        engine.ClearDeviceResources();
    }
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc > 2 && std::string(argv[1]) == "--render") {
        (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        wind::GraphicsDevice graphics;
        const std::string narrow(argv[2]);
        const bool rendered = graphics.Initialize() &&
                              RenderShowcase(graphics, std::wstring(narrow.begin(), narrow.end()));
        graphics.Shutdown();
        std::printf(rendered ? "rendered %s\n" : "render FAILED for %s\n", argv[2]);
        return rendered ? 0 : 1;
    }
    if (argc > 1 && std::string(argv[1]) == "--probe-clip") {
        wind::GraphicsDevice graphics;
        if (graphics.Initialize()) {
            ProbeClipConsistency(graphics);
        }
        graphics.Shutdown();
        return 0;
    }
    if (argc > 1) {
        g_seed =static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 0));
    }
    const int rounds = (argc > 2) ? std::max(1, std::atoi(argv[2])) : 60;
    const auto start = std::chrono::steady_clock::now();
    std::printf("wind_fuzz_test seed=0x%08X rounds=%d\n", g_seed, rounds);
    Rng rng(g_seed);

    std::printf("[ RUN  ] AppConfig fuzz\n");
    std::fflush(stdout);
    bool ok = FuzzConfig(rng, rounds * 10);

    wind::GraphicsDevice graphics;
    if (ok) {
        std::printf("[ RUN  ] GraphicsDevice::Initialize\n");
        ok = CHECK(graphics.Initialize());
    }
    if (ok) {
        std::printf("[ RUN  ] StrokeEngine fuzz (full-replay pixel oracle)\n");
        std::fflush(stdout);
        EngineFuzzer fuzzer(graphics, rng);
        ok = CHECK(fuzzer.Init());
        for (int r = 0; ok && r < rounds; ++r) {
            ok = fuzzer.RunRound(r);
        }
        g_round = -1;
        std::printf("         %zu strict checks (worst: %zu px, max delta %d); %zu loose checks (worst: %zu px > 64, "
                    "max delta %d)\n",
                    fuzzer.strictChecks, fuzzer.worstStrictPixels, fuzzer.worstStrictDelta, fuzzer.looseChecks,
                    fuzzer.worstLooseBig, fuzzer.worstLooseDelta);
        std::printf("         %zu Lasso edits applied (%zu strokes selected afterwards, summed)\n", fuzzer.lassoEdits,
                    fuzzer.lassoSelected);
    }
    if (ok) {
        std::printf("[ RUN  ] Replay cost per stroke kind\n");
        std::fflush(stdout);
        ok = BenchmarkReplayKinds(graphics, rng);
    }
    if (ok) {
        std::printf("[ RUN  ] Whole-stroke erase benchmark\n");
        std::fflush(stdout);
        ok = BenchmarkErase(graphics, rng);
    }
    if (ok) {
        std::printf("[ RUN  ] Lasso drag overlay parity (cached group == dropped result)\n");
        std::fflush(stdout);
        ParityStats parity;
        for (int r = 0; ok && r < std::max(8, rounds); ++r) {
            ok = CheckDragOverlayParity(graphics, rng, r, parity);
        }
        g_round = -1;
        std::printf("         %zu drags (worst: %zu px, max delta %d off the canvas edge)\n", parity.checks,
                    parity.worstPixels, parity.worstDelta);
    }
    if (ok) {
        std::printf("[ RUN  ] Lasso loop / group drag frame cost\n");
        std::fflush(stdout);
        ok = BenchmarkLassoAndDrag(graphics, rng);
    }
    if (ok) {
        std::printf("[ RUN  ] Smoothed freehand provisional tip & 5000-pt Highlighter\n");
        std::fflush(stdout);
        ok = BenchmarkFreehandAndHighlighter(graphics);
    }
    graphics.Shutdown();

    const long long elapsedMs = static_cast<long long>(MillisSince(start));
    if (!ok || g_failures != 0) {
        std::fprintf(stderr, "FUZZ TEST FAILED: %d failure(s) in %lld ms (seed 0x%08X)\n", g_failures, elapsedMs,
                     g_seed);
        return 1;
    }
    std::printf("FUZZ TEST PASSED in %lld ms\n", elapsedMs);
    return 0;
}
