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

enum class SelectionHandle : uint8_t {
    None,
    TopLeft,
    TopRight,
    BottomRight,
    BottomLeft,
};

enum class SnapKind : uint8_t {
    None,
    Endpoint,
    Midpoint,
    Edge,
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
//   Lasso               never inks: the lasso loop, selection box and any
//                       dragged / cloned group are drawn in the live overlay.
//
// Every per-stroke style (color, width, smoothing, fill, dash, corner radius,
// double arrowheads) is captured on the Stroke at BeginStroke(), so undo /
// replay always reproduces each stroke exactly, even after AppConfig changes.
//
// Lasso selection is a set of completedStrokes_ indices. Every edit that can
// shift indices (undo / redo / clear / delete) rebuilds or clears it, so it
// never goes stale. A selection only exists while the Lasso tool is active.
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
    // With the Lasso tool these drive selection drags instead: a drag from
    // inside the selection moves it (Alt: clones it), anywhere else draws a
    // lasso loop; a short click picks the topmost stroke. Shift adds to /
    // toggles the selection, or constrains a move to 45-degree steps.
    void BeginStroke(D2D1_POINT_2F pt, bool shiftHeld, float pressure = -1.0f, bool altHeld = false,
                     bool isStylus = false);
    void AddStrokePoint(D2D1_POINT_2F pt, bool shiftHeld, float pressure = -1.0f, bool altHeld = false);
    void EndStroke(D2D1_POINT_2F pt, bool shiftHeld, float pressure = -1.0f, bool altHeld = false);
    void CancelActiveStroke();

    // Tracks cursor for Eraser circular ring and shape snap preview.
    void UpdateCursor(D2D1_POINT_2F pt, bool insideCanvas, bool altHeld = false);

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
    // Passing `clipRect` lets live Highlighter overlays build geometry only for segments touching the dirty region.
    void RenderLiveOverlay(ID2D1Factory1* factory, ID2D1DeviceContext* canvasContext,
                           const D2D1_RECT_F* clipRect = nullptr) const;

    bool HasPendingUpdate() const noexcept;
    // True while any pointer drag is in progress (ink stroke or Lasso drag).
    bool IsDrawing() const noexcept;
    size_t GetStrokeCount() const noexcept;
    const std::vector<Stroke>& GetCompletedStrokes() const noexcept { return completedStrokes_; }
    bool HasSnapIndicator() const noexcept { return snapIndicatorVisible_; }
    SnapKind SnapIndicatorKind() const noexcept { return snapIndicatorKind_; }
    D2D1_POINT_2F SnapIndicatorPosition() const noexcept { return snapIndicatorPos_; }

    // Lasso selection & stroke clipboard. Offsets are physical pixels; every
    // edit is one undoable history step and is presented through dirty rects
    // on the next FlushToInkTarget().
    bool HasSelection() const noexcept;
    size_t GetSelectedCount() const noexcept;
    bool HasClipboard() const noexcept;
    bool IsPointInSelection(D2D1_POINT_2F pt) const noexcept;
    SelectionHandle HitTestSelectionHandle(D2D1_POINT_2F pt) const noexcept;
    bool IsSelecting() const noexcept;         // lasso loop, move, clone or scale drag in progress
    bool IsDraggingSelection() const noexcept; // move or clone drag in progress
    bool IsScalingSelection() const noexcept;  // corner scale drag in progress
    SelectionHandle ActiveScaleHandle() const noexcept;
    D2D1_RECT_F GetSelectionBox() const noexcept;
    bool SelectAll();
    // Cancels any selection drag and drops the selection; true if anything changed.
    bool ClearSelection();
    bool NudgeSelection(float dx, float dy);
    bool DuplicateSelection();
    bool CopySelection();
    bool CutSelection();
    // Pastes centred on *targetCenter when it lies on the canvas, else offset
    // from the copied position by one step per consecutive paste. Switches to
    // the Lasso tool and selects the pasted strokes.
    bool PasteClipboard(const D2D1_POINT_2F* targetCenter = nullptr);
    bool DeleteSelection();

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

    // Exact before/after points for a scaled stroke so undo / redo remain
    // bit-exact even after shrinking to minimum size.
    struct TransformedStroke {
        size_t index = 0;
        std::vector<D2D1_POINT_2F> beforePoints;
        std::vector<D2D1_POINT_2F> afterPoints;
    };

    // Reversible history entry. Removals record each stroke's index in
    // descending order, so undo re-inserts them in reverse to restore Z-order.
    struct HistoryAction {
        enum class Kind {
            AddStroke,    // one drawn stroke, appended
            AddStrokes,   // `count` strokes appended at once (clone / duplicate / paste)
            EraseStrokes, // whole-stroke eraser swipe, Lasso delete or cut
            MoveStrokes,  // `indices` translated by (dx, dy)
            ScaleStrokes, // corner scale via `transformed`
        };
        Kind kind = Kind::AddStroke;
        Stroke stroke;                      // populated while in redoStack_ for AddStroke
        std::vector<Stroke> strokes;        // populated while in redoStack_ for AddStrokes
        size_t count = 0;                   // AddStrokes
        std::vector<RemovedStroke> removed; // EraseStrokes
        std::vector<size_t> indices;        // MoveStrokes
        float dx = 0.0f;                    // MoveStrokes
        float dy = 0.0f;
        std::vector<TransformedStroke> transformed; // ScaleStrokes
    };

    enum class SelectionDrag { None, Lasso, Move, Clone, Scale };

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

    void BeginSelectionDrag(D2D1_POINT_2F pt, bool shiftHeld, bool altHeld);
    void UpdateSelectionDrag(D2D1_POINT_2F pt, bool shiftHeld);
    void EndSelectionDrag(D2D1_POINT_2F pt, bool shiftHeld);
    void CancelSelectionDrag();
    void FinishClickSelect(D2D1_POINT_2F pt, bool shiftHeld, bool insideSelection);
    bool DragEngaged() const noexcept;
    D2D1_POINT_2F DragOffset() const noexcept;
    bool ShowsDraggedGroup() const noexcept;
    bool ShowsScaledGroup() const noexcept;
    bool UsesScaledBitmapPreview() const noexcept;
    bool ShowsLassoLoop() const noexcept;
    bool ExtendLasso(D2D1_POINT_2F pt, D2D1_RECT_F& changed);
    int HitTopmostStroke(D2D1_POINT_2F pt) const;
    bool IsSelected(size_t index) const noexcept;
    void SetSelection(std::vector<size_t> indices);
    void SetSelectionHidden(bool hidden);
    D2D1_RECT_F SelectionBox() const noexcept;
    D2D1_RECT_F CurrentSelectionBox() const noexcept;
    D2D1_RECT_F ComputeSelectionGeomBounds() const noexcept;
    void UpdateScaleTransform();
    void ApplyTransformedStrokes(const std::vector<TransformedStroke>& items, bool useAfter);
    bool ComputeSelectionBoxOverlayBounds(D2D1_RECT_F& bounds) const;
    float LassoOverlayPad() const noexcept;
    bool HasSelectionOverlay() const noexcept;
    void RefreshSelectionOverlay(const D2D1_RECT_F* lassoChange = nullptr);
    bool TryCaptureDragGroupFromInkTarget(ID2D1BitmapRenderTarget* inkTarget);
    void EnsureDragGroupCache(ID2D1BitmapRenderTarget* inkTarget, ID2D1Factory* factory,
                              bool allowDownsample = false);
    void ReleaseDragGroupCache() noexcept;
    void EnsureSelectionAuraCache(ID2D1BitmapRenderTarget* inkTarget, ID2D1Factory* factory);
    void ReleaseSelectionAuraCache() noexcept;
    void UpdateLivePreSelection(ID2D1BitmapRenderTarget* inkTarget, ID2D1Factory* factory);
    void ReleasePreSelectAuraCache() noexcept;
    void DrawSelectionOverlay(ID2D1Factory* factory, ID2D1DeviceContext* context, ID2D1SolidColorBrush* brush,
                              ID2D1StrokeStyle* roundStyle) const;
    std::vector<Stroke> CopySelectedStrokes() const;
    void AppendStrokes(std::vector<Stroke> strokes, float dx, float dy);
    void TranslateStrokes(const std::vector<size_t>& indices, float dx, float dy, bool replayOldBounds);
    void PushHistory(HistoryAction action);

    bool ComputePreviewBounds(D2D1_RECT_F& bounds) const;
    void RefreshPreview(bool incrementalHighlighter, const D2D1_POINT_2F* previousTentative = nullptr);
    void RefreshHighlighterTentative(bool prevValid, D2D1_POINT_2F prevPt);
    void RefreshEraserRing();
    float EraserRingRadius() const noexcept;
    bool FindSnapTarget(D2D1_POINT_2F pt, D2D1_POINT_2F& outTarget,
                        const D2D1_POINT_2F* excludePoint = nullptr,
                        SnapKind* outKind = nullptr) const noexcept;
    D2D1_POINT_2F ResolveActiveShapeEnd(SnapKind* outKind = nullptr) const noexcept;
    void RefreshSnapIndicator();
    void DrawSnapIndicator(ID2D1DeviceContext* context, ID2D1SolidColorBrush* brush,
                           ID2D1StrokeStyle* roundStyle) const;
    void RefreshVirtualCursor();
    D2D1_RECT_F VirtualCursorBounds() const noexcept;
    void DrawVirtualCursor(ID2D1DeviceContext* context, ID2D1SolidColorBrush* brush) const;
    void AddDirty(const D2D1_RECT_F& rect) noexcept;

    void RequestRegionReplay(const D2D1_RECT_F& region, bool invalidatesInkSync = true);
    bool ReplayAll(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget);
    // Clears and redraws only pendingReplayRegion_ (strokes whose cached bounds
    // intersect it), so erasing / undoing one stroke costs O(local ink), not
    // a full replay of the whole drawing plus a full-screen present.
    bool ReplayRegion(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget);
    bool ReplayStrokes(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget, const D2D1_RECT_F* region);
    bool DrawPendingInk(ID2D1Factory1* factory, ID2D1BitmapRenderTarget* inkTarget);
    ID2D1StrokeStyle* EnsureStrokeStyle(ID2D1Factory* factory) const;
    ID2D1StrokeStyle* EnsureDashedStrokeStyle(ID2D1Factory* factory) const;
    ID2D1StrokeStyle* EnsureSelectionDashStyle(ID2D1Factory* factory) const;
    ID2D1StrokeStyle* EnsureSelectionBoxDashStyle(ID2D1Factory* factory) const;
    ID2D1StrokeStyle* EnsureSelectionBoxHaloDashStyle(ID2D1Factory* factory) const;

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
    bool inkTargetSynced_ = false;       // true when inkTarget_ matches all unhidden completedStrokes_

    // Active stroke. Freehand tools keep every (filtered) point even while in
    // Shift straight-line mode, so releasing Shift restores the freehand path.
    bool drawing_ = false;
    bool wholeStrokeErasing_ = false;
    std::vector<RemovedStroke> activeRemovedStrokes_;
    Stroke activeStroke_{};
    D2D1_POINT_2F startPoint_{};
    D2D1_POINT_2F currentPoint_{};
    bool shiftHeld_ = false;
    bool altHeld_ = false;
    size_t flushedSegments_ = 0;
    // Freehand capture filter, latched from config_ at BeginStroke().
    float minPointSpacing_ = 1.0f; // physical pixels
    float emaAlpha_ = 1.0f;        // 1.0 = stabilizer off
    bool activeHasPressure_ = false;
    float lastPressure_ = 0.5f;
    // Provisional sub-spacing tip: tracks the latest EMA-filtered position while
    // closer than minPointSpacing_ to activeStroke_.points.back(), so Pen and
    // Highlighter advance every vblank without altering recorded stroke points.
    D2D1_POINT_2F tentativePoint_{};
    float tentativePressure_ = 0.5f;
    bool tentativeValid_ = false;
    mutable std::vector<D2D1_POINT_2F> liveOverlayPts_;
    mutable std::vector<float> liveOverlayPressures_;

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
    bool hoverAltHeld_ = false;
    bool hardwareEraserRing_ = false;
    D2D1_RECT_F ringBounds_{};
    bool ringValid_ = false;

    // Shape endpoint / midpoint / edge snap indicator (hover before click, or active endPoint during drag).
    D2D1_POINT_2F snapIndicatorPos_{};
    SnapKind snapIndicatorKind_ = SnapKind::None;
    bool snapIndicatorVisible_ = false;
    D2D1_RECT_F snapIndicatorBounds_{};
    bool snapIndicatorValid_ = false;

    // Lasso selection (ascending completedStrokes_ indices) and its drags.
    std::vector<size_t> selectedIndices_;
    D2D1_RECT_F selectionBounds_{};       // conservative union of cached stroke bounds (replay / dirty rects)
    D2D1_RECT_F selectionVisualBounds_{}; // exact tight union of strokes + aura outline (selection box)
    SelectionDrag selectionDrag_ = SelectionDrag::None;
    SelectionHandle scaleHandle_ = SelectionHandle::None;
    D2D1_RECT_F scaleStartGeomBounds_{};  // raw point bounds anchored at start of corner scale
    D2D1_POINT_2F scaleAnchor_{};
    float scaleSx_ = 1.0f;
    float scaleSy_ = 1.0f;
    D2D1_RECT_F scaledVisualBounds_{};    // live tight visual bounds during corner scale
    D2D1_RECT_F scaledStrokeBounds_{};    // live conservative stroke bounds during corner scale
    float scaleEdgePadL_ = 0.0f;          // visual-bounds margin around scaleStartGeomBounds_
    float scaleEdgePadR_ = 0.0f;
    float scaleEdgePadT_ = 0.0f;
    float scaleEdgePadB_ = 0.0f;
    float scaleMaxStrokePad_ = 0.0f;      // worst conservative stroke pad across selected strokes
    D2D1_RECT_F scaleBitmapSourceRect_{}; // initial whole-pixel source rect of cached scale bitmap
    bool scaleUseBitmapPreview_ = false;  // heavy selections preview via GPU-scaled dragGroupBitmap_
    // The loop's last vertex is always the exact pointer position; earlier
    // vertices are kept only where the path bends (see ExtendLasso()).
    std::vector<D2D1_POINT_2F> lassoPoints_;
    std::vector<D2D1_POINT_2F> lassoRun_; // raw samples since the last fixed vertex
    D2D1_RECT_F lassoBounds_{};     // unpadded bounds of every lasso sample so far
    D2D1_POINT_2F dragStart_{};
    D2D1_POINT_2F dragCurrent_{};
    float dragTravel_ = 0.0f;       // farthest distance from dragStart_ so far
    bool dragShift_ = false;        // Shift as of the latest drag sample
    bool lassoAdditive_ = false;    // Shift was held when the lasso began
    // During a move drag the selected strokes are left out of the ink layer
    // and drawn translated in the live overlay, so dragging never replays ink.
    bool selectionHidden_ = false;
    // What the overlay currently shows, tracked per part so each change
    // dirties only the pixels it can touch.
    D2D1_RECT_F boxOverlayBounds_{};   // selection box, plus the dragged group inside it
    bool boxOverlayValid_ = false;
    bool groupOverlayShown_ = false;
    bool scaleOverlayShown_ = false;
    SelectionHandle overlayScaleHandle_ = SelectionHandle::None;
    float overlayScaleSx_ = 1.0f;
    float overlayScaleSy_ = 1.0f;
    mutable std::vector<D2D1_POINT_2F> scaleScratchPts_;
    D2D1_RECT_F lassoOverlayBounds_{};
    bool lassoOverlayValid_ = false;
    // A move / clone drag blits the group from this bitmap, rendered once when
    // the drag engages, instead of re-tessellating every stroke every frame.
    ComPtr<ID2D1Bitmap> dragGroupBitmap_;
    D2D1_RECT_F dragGroupRect_{};       // whole-pixel canvas area the bitmap covers at zero offset
    bool dragGroupCacheTried_ = false;  // once per drag; without a bitmap the strokes are drawn directly
    // Per-stroke glow around the selected strokes, cached once per selection
    // with the stroke interiors knocked out so ink colors stay pure.
    ComPtr<ID2D1Bitmap> selectionAuraBitmap_;
    D2D1_RECT_F selectionAuraRect_{};   // whole-pixel canvas area at zero offset
    bool selectionAuraCacheTried_ = false;
    // Live pre-select alpha outline while sweeping a lasso loop: updated
    // incrementally at frame boundaries so hovering strokes highlight without stalling input.
    std::vector<size_t> preSelectedIndices_;
    bool lassoPreSelectDirty_ = false;
    ComPtr<ID2D1BitmapRenderTarget> preSelectMaskTarget_;
    ComPtr<ID2D1BitmapRenderTarget> preSelectExpandedTarget_;
    ComPtr<ID2D1BitmapRenderTarget> preSelectAuraTarget_;
    ComPtr<ID2D1Bitmap> preSelectAuraBitmap_;
    D2D1_RECT_F preSelectAuraRect_{};   // bounds of currently outlined pre-selected strokes
    bool preSelectAuraValid_ = false;
    std::vector<Stroke> clipboardStrokes_;
    int pasteSerial_ = 0; // consecutive pastes without a target point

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
    mutable ComPtr<ID2D1Factory> selectionDashFactory_;
    mutable ComPtr<ID2D1StrokeStyle> selectionDashStyle_;
    mutable ComPtr<ID2D1Factory> selectionBoxDashFactory_;
    mutable ComPtr<ID2D1StrokeStyle> selectionBoxDashStyle_;
    mutable ComPtr<ID2D1StrokeStyle> selectionBoxHaloDashStyle_;
};

} // namespace wind
