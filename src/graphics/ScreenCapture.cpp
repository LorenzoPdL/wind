#include "ScreenCapture.h"

#include <dxgi1_2.h>

#include <utility>

#include "GraphicsDevice.h"

#pragma comment(lib, "gdi32.lib")

namespace wind {

namespace {

constexpr UINT kAcquireTimeoutMs = 50;

bool LuidEquals(const LUID& a, const LUID& b) {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

// Locates the DXGI output that drives `monitorHandle` and reports the LUID of
// the adapter that owns it. Refreshes the factory if the display topology changed.
bool FindOutputForMonitor(IDXGIFactory2* factory,
                          HMONITOR monitorHandle,
                          ComPtr<IDXGIOutput1>& outOutput,
                          LUID& outAdapterLuid) {
    ComPtr<IDXGIFactory1> activeFactory;
    if (factory && factory->IsCurrent()) {
        activeFactory = factory;
    } else if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&activeFactory)))) {
        activeFactory = factory;
    }
    if (!activeFactory) {
        return false;
    }

    ComPtr<IDXGIAdapter1> adapter;
    for (UINT adapterIndex = 0;
         SUCCEEDED(activeFactory->EnumAdapters1(adapterIndex, adapter.ReleaseAndGetAddressOf()));
         ++adapterIndex) {
        DXGI_ADAPTER_DESC1 adapterDesc{};
        if (FAILED(adapter->GetDesc1(&adapterDesc))) {
            continue;
        }

        ComPtr<IDXGIOutput> output;
        for (UINT outputIndex = 0;
             SUCCEEDED(adapter->EnumOutputs(outputIndex, output.ReleaseAndGetAddressOf()));
             ++outputIndex) {
            DXGI_OUTPUT_DESC outputDesc{};
            if (FAILED(output->GetDesc(&outputDesc)) || outputDesc.Monitor != monitorHandle) {
                continue;
            }
            if (FAILED(output.As(&outOutput))) {
                return false;
            }
            outAdapterLuid = adapterDesc.AdapterLuid;
            return true;
        }
    }
    return false;
}

bool GetDeviceAdapterLuid(IDXGIDevice* dxgiDevice, LUID& outLuid) {
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice->GetAdapter(&adapter))) {
        return false;
    }
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(adapter->GetDesc(&desc))) {
        return false;
    }
    outLuid = desc.AdapterLuid;
    return true;
}

D3D11_TEXTURE2D_DESC MakeFrozenTextureDesc(UINT width, UINT height) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc = { 1, 0 };
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = 0;
    return desc;
}

// Wraps a frozen texture as a 96-DPI, alpha-ignored D2D bitmap and packages
// the result. Returns an invalid frame on failure.
CapturedFrame WrapFrozenTexture(GraphicsDevice& graphics,
                                ComPtr<ID3D11Texture2D> texture,
                                UINT width,
                                UINT height,
                                const MonitorInfo& monitor,
                                CaptureMethod method) {
    CapturedFrame frame;

    ComPtr<IDXGISurface> surface;
    HRESULT hr = texture.As(&surface);
    if (FAILED(hr)) {
        DebugLogHr(L"ScreenCapture: QueryInterface(IDXGISurface)", hr);
        return frame;
    }

    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);

    ComPtr<ID2D1Bitmap1> bitmap;
    hr = graphics.GetD2DContext()->CreateBitmapFromDxgiSurface(surface.Get(), &props, &bitmap);
    if (FAILED(hr)) {
        DebugLogHr(L"ScreenCapture: CreateBitmapFromDxgiSurface", hr);
        return frame;
    }

    frame.texture = std::move(texture);
    frame.bitmap = std::move(bitmap);
    frame.width = width;
    frame.height = height;
    frame.dpiX = monitor.dpiX;
    frame.dpiY = monitor.dpiY;
    frame.method = method;
    return frame;
}

bool IsUnpopulatedFrame(const DXGI_OUTDUPL_FRAME_INFO& info) {
    return info.LastPresentTime.QuadPart == 0 && info.AccumulatedFrames == 0;
}

CapturedFrame CaptureWithDesktopDuplication(GraphicsDevice& graphics, const MonitorInfo& monitor) {
    const UINT width = static_cast<UINT>(monitor.Width());
    const UINT height = static_cast<UINT>(monitor.Height());

    ComPtr<IDXGIOutput1> output1;
    LUID outputAdapterLuid{};
    if (!FindOutputForMonitor(graphics.GetDXGIFactory(), monitor.handle, output1, outputAdapterLuid)) {
        DebugLog(L"ScreenCapture: no DXGI output for monitor, using GDI.");
        return {};
    }

    LUID deviceAdapterLuid{};
    if (!GetDeviceAdapterLuid(graphics.GetDXGIDevice(), deviceAdapterLuid) ||
        !LuidEquals(outputAdapterLuid, deviceAdapterLuid)) {
        // Hybrid GPU / WARP: DuplicateOutput would fail with E_INVALIDARG.
        DebugLog(L"ScreenCapture: monitor is on a different adapter, using GDI.");
        return {};
    }

    ComPtr<IDXGIOutputDuplication> duplication;
    HRESULT hr = output1->DuplicateOutput(graphics.GetD3DDevice(), &duplication);
    if (FAILED(hr)) {
        DebugLogHr(L"ScreenCapture: DuplicateOutput", hr);
        return {};
    }

    DXGI_OUTDUPL_DESC duplDesc{};
    duplication->GetDesc(&duplDesc);
    if (duplDesc.Rotation != DXGI_MODE_ROTATION_IDENTITY &&
        duplDesc.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
        DebugLog(L"ScreenCapture: rotated output, using GDI.");
        return {};
    }

    CURSORINFO cursorInfo{};
    cursorInfo.cbSize = sizeof(cursorInfo);
    const bool cursorOnMonitor = GetCursorInfo(&cursorInfo) &&
                                 (cursorInfo.flags & CURSOR_SHOWING) != 0 &&
                                 PtInRect(&monitor.bounds, cursorInfo.ptScreenPos) != FALSE;

    bool sawPointerVisible = false;
    bool sawPointerShape = false;
    const auto trackPointerSeparation = [&](const DXGI_OUTDUPL_FRAME_INFO& info) {
        if (info.PointerPosition.Visible) {
            sawPointerVisible = true;
        }
        if (info.PointerShapeBufferSize > 0) {
            sawPointerShape = true;
        }
    };

    DXGI_OUTDUPL_FRAME_INFO frameInfo{};
    ComPtr<IDXGIResource> desktopResource;
    hr = duplication->AcquireNextFrame(kAcquireTimeoutMs, &frameInfo, &desktopResource);
    if (SUCCEEDED(hr)) {
        trackPointerSeparation(frameInfo);
    }
    if (SUCCEEDED(hr) && IsUnpopulatedFrame(frameInfo)) {
        // The first frame right after DuplicateOutput can be empty; retry once.
        desktopResource.Reset();
        duplication->ReleaseFrame();
        frameInfo = {};
        hr = duplication->AcquireNextFrame(kAcquireTimeoutMs, &frameInfo, &desktopResource);
        if (SUCCEEDED(hr)) {
            trackPointerSeparation(frameInfo);
        }
        if (SUCCEEDED(hr) && IsUnpopulatedFrame(frameInfo)) {
            desktopResource.Reset();
            duplication->ReleaseFrame();
            DebugLog(L"ScreenCapture: duplication produced no populated frame, using GDI.");
            return {};
        }
    }
    if (FAILED(hr)) {
        // Includes DXGI_ERROR_WAIT_TIMEOUT, DXGI_ERROR_ACCESS_LOST and E_ACCESSDENIED.
        DebugLogHr(L"ScreenCapture: AcquireNextFrame", hr);
        return {};
    }

    // When a visible cursor sits on the target monitor, DXGI only leaves it out
    // of the desktop texture if the driver separated it into the pointer plane.
    // Otherwise (common with software cursors / AMD MPO) the cursor is baked
    // directly into the pixels; fall back to GDI BitBlt for a cursor-free grab.
    if (cursorOnMonitor && !(sawPointerVisible && sawPointerShape)) {
        desktopResource.Reset();
        duplication->ReleaseFrame();
        duplication.Reset();
        DebugLog(L"ScreenCapture: DXGI did not separate hardware cursor, using GDI.");
        return {};
    }

    // From here on a frame is held and must be released before returning.
    ComPtr<ID3D11Texture2D> frozenTex;
    {
        ComPtr<ID3D11Texture2D> srcTex;
        hr = desktopResource.As(&srcTex);
        if (FAILED(hr)) {
            DebugLogHr(L"ScreenCapture: QueryInterface(ID3D11Texture2D)", hr);
        } else {
            D3D11_TEXTURE2D_DESC srcDesc{};
            srcTex->GetDesc(&srcDesc);
            if (srcDesc.Width != width || srcDesc.Height != height ||
                srcDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
                srcDesc.SampleDesc.Count != 1) {
                // HDR (FP16), rotated or mismatched surfaces: GDI returns tone-mapped SDR.
                DebugLog(L"ScreenCapture: unsupported duplication surface, using GDI.");
            } else {
                const D3D11_TEXTURE2D_DESC desc = MakeFrozenTextureDesc(width, height);
                hr = graphics.GetD3DDevice()->CreateTexture2D(&desc, nullptr, &frozenTex);
                if (FAILED(hr)) {
                    DebugLogHr(L"ScreenCapture: CreateTexture2D (duplication)", hr);
                    frozenTex.Reset();
                } else {
                    graphics.GetD3DContext()->CopyResource(frozenTex.Get(), srcTex.Get());
                }
            }
        }
    }

    desktopResource.Reset();
    duplication->ReleaseFrame();
    duplication.Reset();

    if (!frozenTex) {
        return {};
    }
    return WrapFrozenTexture(graphics, std::move(frozenTex), width, height, monitor,
                             CaptureMethod::DxgiDesktopDuplication);
}

CapturedFrame CaptureWithGdi(GraphicsDevice& graphics, const MonitorInfo& monitor) {
    const int width = monitor.Width();
    const int height = monitor.Height();
    if (width <= 0 || height <= 0) {
        return {};
    }

    ScopedWindowDc screenDc(nullptr);
    if (!screenDc.Get()) {
        DebugLog(L"ScreenCapture: GetDC(nullptr) failed.");
        return {};
    }

    UniqueMemoryDc memoryDc(CreateCompatibleDC(screenDc.Get()));
    if (!memoryDc.Get()) {
        DebugLog(L"ScreenCapture: CreateCompatibleDC failed.");
        return {};
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    UniqueHBitmap dib(CreateDIBSection(screenDc.Get(), &bmi, DIB_RGB_COLORS, &bits, nullptr, 0));
    if (!dib.Get() || !bits) {
        DebugLog(L"ScreenCapture: CreateDIBSection failed.");
        return {};
    }

    // Use SRCCOPY without CAPTUREBLT: under DWM it captures the composited
    // desktop cleanly without baking the cursor or hiding/flickering the pointer.
    const HGDIOBJ previous = SelectObject(memoryDc.Get(), dib.Get());
    const BOOL blitOk = BitBlt(memoryDc.Get(), 0, 0, width, height, screenDc.Get(),
                               monitor.bounds.left, monitor.bounds.top, SRCCOPY);
    SelectObject(memoryDc.Get(), previous);
    GdiFlush();

    if (!blitOk) {
        DebugLog(L"ScreenCapture: BitBlt failed.");
        return {};
    }

    const UINT texWidth = static_cast<UINT>(width);
    const UINT texHeight = static_cast<UINT>(height);
    const D3D11_TEXTURE2D_DESC desc = MakeFrozenTextureDesc(texWidth, texHeight);
    const D3D11_SUBRESOURCE_DATA initialData{ bits, texWidth * 4u, 0 };

    ComPtr<ID3D11Texture2D> texture;
    const HRESULT hr = graphics.GetD3DDevice()->CreateTexture2D(&desc, &initialData, &texture);
    if (FAILED(hr)) {
        DebugLogHr(L"ScreenCapture: CreateTexture2D (GDI)", hr);
        return {};
    }

    return WrapFrozenTexture(graphics, std::move(texture), texWidth, texHeight, monitor,
                             CaptureMethod::GdiBitBltFallback);
}

} // namespace

CapturedFrame ScreenCapture::CaptureMonitor(GraphicsDevice& graphics, const MonitorInfo& monitor) {
    if (!graphics.IsInitialized() || !monitor.IsValid()) {
        DebugLog(L"ScreenCapture: graphics not initialized or monitor invalid.");
        return {};
    }

    CapturedFrame frame = CaptureWithDesktopDuplication(graphics, monitor);
    if (frame.IsValid()) {
        return frame;
    }

    frame = CaptureWithGdi(graphics, monitor);
    if (!frame.IsValid()) {
        DebugLog(L"ScreenCapture: all capture methods failed.");
    }
    return frame;
}

} // namespace wind
