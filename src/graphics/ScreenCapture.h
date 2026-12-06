#pragma once

#include "../core/ComUtil.h"

#include <windows.h>

#include <d2d1_1.h>
#include <d3d11.h>

#include "../core/MonitorUtil.h"

namespace wind {

class GraphicsDevice;

enum class CaptureMethod {
    None,
    DxgiDesktopDuplication,
    GdiBitBltFallback
};

// A frozen snapshot of one monitor, resident in VRAM as a D3D11 texture and
// wrapped as a D2D bitmap (96 DPI, so one bitmap pixel == one display pixel).
struct CapturedFrame {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID2D1Bitmap1> bitmap;
    UINT width = 0;
    UINT height = 0;
    UINT dpiX = 96;
    UINT dpiY = 96;
    CaptureMethod method = CaptureMethod::None;

    bool IsValid() const { return texture && bitmap && width > 0 && height > 0; }
    void Reset() {
        bitmap.Reset();
        texture.Reset();
        width = 0;
        height = 0;
        dpiX = 96;
        dpiY = 96;
        method = CaptureMethod::None;
    }
};

class ScreenCapture {
public:
    // Captures the given monitor on demand. Tries DXGI Desktop Duplication
    // first (GPU-to-GPU copy, duplication object destroyed before returning)
    // and falls back to GDI BitBlt whenever duplication is unavailable,
    // times out, or yields a frame that cannot be used as-is (HDR, rotated,
    // cross-adapter). Returns an invalid frame only if both paths fail.
    static CapturedFrame CaptureMonitor(GraphicsDevice& graphics, const MonitorInfo& monitor);
};

} // namespace wind
