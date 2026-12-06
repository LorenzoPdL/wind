#pragma once

#include "../core/AppConfig.h"
#include "../core/ComUtil.h"
#include "DrawingTypes.h"

#include <windows.h>

#include <d2d1.h>
#include <d2d1_1.h>

#include <cstddef>
#include <vector>

namespace wind {

struct DirtyUpdate {
    bool needsRender = false;
    bool fullRedraw = false;
    RECT dirtyRect{}; // physical pixels, valid when needsRender && !fullRedraw
};

// Batched drawing pipeline with a pure-vector undo history.
//
// Pointer input is only recorded here; nothing touches the GPU until the
// canvas calls FlushToInkTarget() once per frame. Completed strokes live only
// as lightweight Stroke vectors: undo / clear wipe the cached ink layer and
// replay the remaining vectors in one pass (no bitmap snapshots, ever).
//
// Where each stroke kind is drawn while dragging:
//   Pen (freehand)      incremental Bezier segments onto inkTarget; live tail in overlay.
//   Eraser              incremental COPY-blend transparent segments onto inkTarget.
//   Highlighter         one unified path geometry in the live overlay, committed once.
//   Line/Arrow/Rect/
//   Ellipse,
//   Shift straight line live overlay preview, committed once on EndStroke.
//
// Every per-stroke style (color, width, smoothing, fill, dash, corner radius,
// double arrowheads) is captured on the Stroke at BeginStroke(), so undo /
// replay always reproduces each stroke exactly, even after AppConfig changes.
class StrokeEngine {
public:
    StrokeEngine() = default;
    ~StrokeEngine() = default;

    // Resets state for a new freeze session on a monitor with the given dimensions & DPI scale.
    void ResetSession(UINT canvasWidth, UINT canvasHeight, float dpiScale);
    // Releases transient interaction/dirty state on Deactivate() while keeping
    // the lightweight CPU-only vector strokes and undo/redo history in memory.
    void PauseSession();
    // Restores the remembered vector history onto a freshly allocated inkTarget
    // for a new Activate() (replaying before the first present so there is no flicker).
    void ResumeSession(UINT canvasWidth,
                       UINT canvasHeight,
                       float dpiScale,
                       ID2D1Factory1* factory,
                       ID2D1BitmapRenderTarget* inkTarget);
    void ClearDeviceResources(); // Releases cached D2D factory/strokeStyle if needed

    // Tool configuration (preserves completed strokes).
    const ToolState& GetState() const noexcept;
    void SetTool(ToolType tool);
    void SetColorIndex(int colorIndex);
    void SetBrushSize(BrushSize size);

    // User preferences (smoothing, custom palette / sizes, shape styles).
    // Sanitized on store; only strokes begun afterwards pick up the new style.
    void SetConfig(const AppConfig& config);
    const AppConfig& GetConfig() const noexcept;

    // High-polling-rate batched pointer ingestion (NEVER renders directly).
    // Coordinates are in physical canvas pixels (0..width, 0..height).
    // `pressure` is normalized Windows Ink pen pressure in [0, 1], or < 0 for mouse / uniform width.
    void BeginStroke(D2D1_POINT_2F pt, bool shiftHeld, float pressure = -1.0f);
    void AddStrokePoint(D2D1_POINT_2F pt, bool shiftHeld, float pressure = -1.0f);
    void EndStroke(D2D1_POINT_2F pt, bool shiftHeld, float pressure = -1.0f);
    void CancelActiveStroke();

    // Tracks cursor for Eraser circular ring preview.
    void UpdateCursor(D2D1_POINT_2F pt, bool insideCanvas);

    // When true, the outer eraser ring is rendered on the GPU hardware cursor
    // plane (CursorManager ARGB HCURSOR), so StrokeEngine skips its software
    // ring to avoid hover dirty-rects and VSync-bound Present1() calls.
    void SetHardwareEraserRing(bool enabled);
    bool HasHardwareEraserRing() const noexcept { return hardwareEraserRing_; }

    // Software cursor drawn in the live overlay while the OS cursor is hidden
    // (scaled-sensitivity drags): a pixel-snapped precision crosshair, or a
    // center dot inside the eraser ring. Moving or hiding it dirties both the
    // previous and the new bounds, so no ghost is ever left behind.
    void SetVirtualCursor(D2D1_POINT_2F pt, bool visible);

    // Vector undo / redo / clear (replays remaining strokes onto inkTarget in a single pass).
    bool Undo(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget);
    bool Redo(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget);
    bool ClearAll(ID2D1BitmapRenderTarget* inkTarget);

    // Called once per VSync/frame by FreezeCanvas:
    // 1. Flushes any pending incremental Pen/Eraser segments or just-completed strokes onto inkTarget.
    // 2. Consumes and returns the accumulated DirtyUpdate (full vs dirty rect).
    DirtyUpdate FlushToInkTarget(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget);

    // Called by FreezeCanvas::RenderLayers() right after drawing Layer 3 (inkTarget):
    // Draws active Highlighter/Shape preview and/or Eraser cursor ring directly onto the canvas target.
    void RenderLiveOverlay(ID2D1Factory1* factory, ID2D1DeviceContext* canvasContext) const;

    bool HasPendingUpdate() const noexcept;
    bool IsDrawing() const noexcept;
    size_t GetStrokeCount() const noexcept;

private:
    // A completed stroke that still has to be drawn onto the ink layer.
    // drawnSegments > 0 means an incremental Pen/Eraser stroke whose first
    // segments are already on the ink layer; only the rest plus the tail remain.
    struct PendingCommit {
        size_t strokeIndex = 0;
        size_t drawnSegments = 0;
    };

    // One stroke removed during a whole-stroke eraser swipe, paired with the
    // index it occupied in completedStrokes_ at the moment it was erased.
    struct RemovedStroke {
        size_t index = 0;
        Stroke stroke;
    };

    // Reversible history entry (either a drawn stroke or a batch of traces
    // removed by a single full-trace eraser drag).
    struct HistoryAction {
        enum class Kind { AddStroke, EraseStrokes };
        Kind kind = Kind::AddStroke;
        Stroke stroke;                      // populated while in redoStack_ for AddStroke
        std::vector<RemovedStroke> removed; // populated for EraseStrokes
    };

    bool IsStraightLineMode() const noexcept;
    bool IsIncrementalInkStroke() const noexcept;
    bool HasUnflushedSegments() const noexcept;

    bool EraseTouchedStrokes(D2D1_POINT_2F a, D2D1_POINT_2F b);
    bool AppendFilteredPoint(D2D1_POINT_2F pt, float pressure);
    bool AppendFinalPoint(D2D1_POINT_2F pt, float pressure);
    bool ApplyShiftState(bool shiftHeld) noexcept;
    void TrackCursorDuringStroke(D2D1_POINT_2F pt);
    void DiscardActiveStroke();
    void SyncHistoryFlags() noexcept;

    bool ComputePreviewBounds(D2D1_RECT_F& bounds) const;
    void RefreshPreview(bool incrementalHighlighter);
    void RefreshEraserRing();
    float EraserRingRadius() const noexcept;
    void RefreshVirtualCursor();
    D2D1_RECT_F VirtualCursorBounds() const noexcept;
    void DrawVirtualCursor(ID2D1DeviceContext* context, ID2D1SolidColorBrush* brush) const;
    void AddDirty(const D2D1_RECT_F& rect) noexcept;

    void RequestRegionReplay(const D2D1_RECT_F& region);
    bool ReplayAll(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget);
    // Clears and redraws only pendingReplayRegion_ (strokes whose cached bounds
    // intersect it), so erasing / undoing one stroke costs O(local ink), not
    // a full replay of the whole drawing plus a full-screen present.
    bool ReplayRegion(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget);
    bool ReplayStrokes(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget, const D2D1_RECT_F* region);
    bool DrawPendingInk(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget);
    ID2D1StrokeStyle* EnsureStrokeStyle(ID2D1Factory* factory) const;
    ID2D1StrokeStyle* EnsureDashedStrokeStyle(ID2D1Factory* factory) const;

    ToolState state_{};
    AppConfig config_ = AppConfig::Default();
    UINT canvasWidth_ = 0;
    UINT canvasHeight_ = 0;
    float dpiScale_ = 1.0f;

    // Vector undo / redo history: the only persistent record of the drawing.
    std::vector<Stroke> completedStrokes_;
    std::vector<HistoryAction> undoStack_;
    std::vector<HistoryAction> redoStack_;
    std::vector<PendingCommit> pendingCommits_;
    bool needsReplay_ = false;           // full ink-layer rebuild (wins over a region)
    D2D1_RECT_F pendingReplayRegion_{};  // whole-pixel area to rebuild, valid when hasReplayRegion_
    bool hasReplayRegion_ = false;

    // Active stroke. Freehand tools keep every (filtered) point even while in
    // Shift straight-line mode, so releasing Shift restores the freehand path.
    bool drawing_ = false;
    bool wholeStrokeErasing_ = false;
    std::vector<RemovedStroke> activeRemovedStrokes_;
    Stroke activeStroke_{};
    D2D1_POINT_2F startPoint_{};
    D2D1_POINT_2F currentPoint_{};
    bool shiftHeld_ = false;
    size_t flushedSegments_ = 0;
    // Freehand capture filter, latched from config_ at BeginStroke().
    float minPointSpacing_ = 1.0f; // physical pixels
    float emaAlpha_ = 1.0f;        // 1.0 = stabilizer off
    bool activeHasPressure_ = false;
    float lastPressure_ = 0.5f;

    // Accumulated invalidation, consumed by FlushToInkTarget().
    D2D1_RECT_F pendingDirtyRect_{};
    bool hasPendingDirty_ = false;
    bool pendingFullRedraw_ = false;

    // Bounds of whatever the live overlay currently shows for the active stroke.
    D2D1_RECT_F previewBounds_{};
    bool previewValid_ = false;

    // Eraser cursor ring.
    D2D1_POINT_2F cursorPos_{};
    bool cursorVisible_ = false;
    bool hardwareEraserRing_ = false;
    D2D1_RECT_F ringBounds_{};
    bool ringValid_ = false;

    // Software (virtual) cursor for scaled-sensitivity drags.
    D2D1_POINT_2F virtualCursorPos_{};
    bool virtualCursorVisible_ = false;
    D2D1_RECT_F virtualCursorBounds_{};
    bool virtualCursorValid_ = false;

    // Factory-scoped cache (lazily created; mutable for the const overlay pass).
    mutable ComPtr<ID2D1Factory> styleFactory_;
    mutable ComPtr<ID2D1StrokeStyle> strokeStyle_;
    mutable ComPtr<ID2D1Factory> dashFactory_;
    mutable ComPtr<ID2D1StrokeStyle> dashedStrokeStyle_;
};

} // namespace wind
