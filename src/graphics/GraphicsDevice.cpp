#include "GraphicsDevice.h"

#include <iterator>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dcomp.lib")

namespace wind {

namespace {

constexpr D3D_FEATURE_LEVEL kFeatureLevels[] = {
    D3D_FEATURE_LEVEL_11_1,
    D3D_FEATURE_LEVEL_11_0,
    D3D_FEATURE_LEVEL_10_1,
    D3D_FEATURE_LEVEL_10_0,
};

HRESULT CreateDeviceForDriver(D3D_DRIVER_TYPE driverType,
                              UINT flags,
                              ComPtr<ID3D11Device>& device,
                              ComPtr<ID3D11DeviceContext>& context) {
    HRESULT hr = D3D11CreateDevice(nullptr, driverType, nullptr, flags,
                                   kFeatureLevels, static_cast<UINT>(std::size(kFeatureLevels)),
                                   D3D11_SDK_VERSION, &device, nullptr, &context);
    if (hr == E_INVALIDARG) {
        // Pre-11.1 runtimes reject D3D_FEATURE_LEVEL_11_1; retry without it.
        hr = D3D11CreateDevice(nullptr, driverType, nullptr, flags,
                               kFeatureLevels + 1, static_cast<UINT>(std::size(kFeatureLevels) - 1),
                               D3D11_SDK_VERSION, &device, nullptr, &context);
    }
    return hr;
}

} // namespace

GraphicsDevice::~GraphicsDevice() {
    Shutdown();
}

bool GraphicsDevice::CreateD3DDevice() {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#if defined(_DEBUG)
    const UINT debugFlags = flags | D3D11_CREATE_DEVICE_DEBUG;
#endif

    const D3D_DRIVER_TYPE driverTypes[] = { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP };
    HRESULT hr = E_FAIL;
    for (const D3D_DRIVER_TYPE driverType : driverTypes) {
#if defined(_DEBUG)
        // The debug layer is only present when the Graphics Tools feature is installed.
        hr = CreateDeviceForDriver(driverType, debugFlags, d3dDevice_, d3dContext_);
        if (FAILED(hr)) {
            hr = CreateDeviceForDriver(driverType, flags, d3dDevice_, d3dContext_);
        }
#else
        hr = CreateDeviceForDriver(driverType, flags, d3dDevice_, d3dContext_);
#endif
        if (SUCCEEDED(hr)) {
            if (driverType == D3D_DRIVER_TYPE_WARP) {
                DebugLog(L"GraphicsDevice: hardware device unavailable, using WARP.");
            }
            return true;
        }
    }

    DebugLogHr(L"GraphicsDevice: D3D11CreateDevice", hr);
    return false;
}

bool GraphicsDevice::Initialize() {
    if (initialized_) {
        return true;
    }

    if (!CreateD3DDevice()) {
        Shutdown();
        return false;
    }

    HRESULT hr = d3dDevice_.As(&dxgiDevice_);
    if (FAILED(hr)) {
        DebugLogHr(L"GraphicsDevice: QueryInterface(IDXGIDevice)", hr);
        Shutdown();
        return false;
    }

    ComPtr<IDXGIAdapter> adapter;
    hr = dxgiDevice_->GetAdapter(&adapter);
    if (FAILED(hr)) {
        DebugLogHr(L"GraphicsDevice: IDXGIDevice::GetAdapter", hr);
        Shutdown();
        return false;
    }

    hr = adapter->GetParent(IID_PPV_ARGS(&dxgiFactory_));
    if (FAILED(hr)) {
        DebugLogHr(L"GraphicsDevice: IDXGIAdapter::GetParent(IDXGIFactory2)", hr);
        Shutdown();
        return false;
    }

    D2D1_FACTORY_OPTIONS factoryOptions{};
#if defined(_DEBUG)
    factoryOptions.debugLevel = D2D1_DEBUG_LEVEL_INFORMATION;
#endif
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factoryOptions,
                           d2dFactory_.ReleaseAndGetAddressOf());
#if defined(_DEBUG)
    if (FAILED(hr)) {
        // D2D debug layer missing: retry without it.
        factoryOptions.debugLevel = D2D1_DEBUG_LEVEL_NONE;
        hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factoryOptions,
                               d2dFactory_.ReleaseAndGetAddressOf());
    }
#endif
    if (FAILED(hr)) {
        DebugLogHr(L"GraphicsDevice: D2D1CreateFactory", hr);
        Shutdown();
        return false;
    }

    hr = d2dFactory_->CreateDevice(dxgiDevice_.Get(), &d2dDevice_);
    if (FAILED(hr)) {
        DebugLogHr(L"GraphicsDevice: ID2D1Factory1::CreateDevice", hr);
        Shutdown();
        return false;
    }

    hr = d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dContext_);
    if (FAILED(hr)) {
        DebugLogHr(L"GraphicsDevice: ID2D1Device::CreateDeviceContext", hr);
        Shutdown();
        return false;
    }
    // All rendering is in physical pixels: keep the context at 96 DPI so
    // DIPs == pixels for any resource created from it.
    d2dContext_->SetDpi(96.0f, 96.0f);
    d2dContext_->SetUnitMode(D2D1_UNIT_MODE_PIXELS);

    // DCompositionCreateDevice3 exposes filter effects (IDCompositionColorMatrixEffect)
    // so FreezeCanvas can remain DWM shader-composed even on WDDM 3.2+ hardware that
    // accelerates opacity in MPO planes.
    ComPtr<IDCompositionDesktopDevice> desktopDevice;
    hr = DCompositionCreateDevice3(d2dDevice_.Get(), IID_PPV_ARGS(&desktopDevice));
    if (SUCCEEDED(hr) && desktopDevice) {
        hr = desktopDevice.As(&dcompDevice3_);
        if (SUCCEEDED(hr)) {
            hr = desktopDevice.As(&dcompDevice_);
        }
    }
    if (FAILED(hr) || !dcompDevice3_ || !dcompDevice_) {
        dcompDevice3_.Reset();
        dcompDevice_.Reset();
        hr = DCompositionCreateDevice(dxgiDevice_.Get(), IID_PPV_ARGS(&dcompDevice_));
    }
    if (FAILED(hr)) {
        DebugLogHr(L"GraphicsDevice: DCompositionCreateDevice", hr);
        Shutdown();
        return false;
    }

    initialized_ = true;
    return true;
}

void GraphicsDevice::Shutdown() {
    if (d2dContext_) {
        d2dContext_->SetTarget(nullptr);
    }
    if (d3dContext_) {
        d3dContext_->ClearState();
        d3dContext_->Flush();
    }

    dcompDevice3_.Reset();
    dcompDevice_.Reset();
    d2dContext_.Reset();
    d2dDevice_.Reset();
    d2dFactory_.Reset();
    dxgiFactory_.Reset();
    dxgiDevice_.Reset();
    d3dContext_.Reset();
    d3dDevice_.Reset();
    initialized_ = false;
}

bool GraphicsDevice::RecoverFromDeviceLost() {
    if (d3dDevice_) {
        const HRESULT reason = d3dDevice_->GetDeviceRemovedReason();
        if (FAILED(reason)) {
            DebugLogHr(L"GraphicsDevice: recovering from device loss, reason", reason);
        }
    }
    // Callers must have released every resource created from the old device
    // (e.g. FreezeCanvas::Deactivate) before invoking recovery.
    Shutdown();
    return Initialize();
}

bool GraphicsDevice::IsInitialized() const {
    return initialized_;
}

void GraphicsDevice::TrimMemory() const {
    if (!initialized_) {
        return;
    }

    d2dContext_->SetTarget(nullptr);
    if (d2dDevice_) {
        d2dDevice_->ClearResources(0);
    }
    d3dContext_->ClearState();
    d3dContext_->Flush();

    ComPtr<IDXGIDevice3> dxgiDevice3;
    if (SUCCEEDED(dxgiDevice_.As(&dxgiDevice3))) {
        dxgiDevice3->Trim();
    }
}

bool GraphicsDevice::PresentBitmapToDCompSurface(IDCompositionSurface* surface,
                                                 ID2D1Bitmap1* source,
                                                 UINT width,
                                                 UINT height,
                                                 bool commit,
                                                 const wchar_t* owner) const {
    if (!d2dContext_ || !dcompDevice_ || !surface || !source || width == 0 || height == 0) {
        return false;
    }

    const wchar_t* tag = (owner != nullptr) ? owner : L"GraphicsDevice";
    const auto logHr = [tag](const wchar_t* step, HRESULT hr) {
        wchar_t context[128]{};
        swprintf_s(context, L"%ls: %ls", tag, step);
        DebugLogHr(context, hr);
    };

    POINT offset{};
    ComPtr<IDXGISurface> dxgiSurface;
    HRESULT hr = surface->BeginDraw(nullptr, IID_PPV_ARGS(&dxgiSurface), &offset);
    if (FAILED(hr)) {
        logHr(IsDeviceLostHr(hr) ? L"IDCompositionSurface::BeginDraw (device lost)"
                                 : L"IDCompositionSurface::BeginDraw",
              hr);
        return false;
    }

    const D2D1_BITMAP_PROPERTIES1 targetProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    ComPtr<ID2D1Bitmap1> target;
    hr = d2dContext_->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &targetProps, &target);
    if (FAILED(hr)) {
        dxgiSurface.Reset();
        surface->EndDraw();
        logHr(IsDeviceLostHr(hr) ? L"CreateBitmapFromDxgiSurface (device lost)"
                                 : L"CreateBitmapFromDxgiSurface",
              hr);
        return false;
    }

    const float ox = static_cast<float>(offset.x);
    const float oy = static_cast<float>(offset.y);
    const D2D1_RECT_F dest = D2D1::RectF(ox, oy, ox + static_cast<float>(width), oy + static_cast<float>(height));

    d2dContext_->SetTarget(target.Get());
    d2dContext_->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    d2dContext_->SetTransform(D2D1::Matrix3x2F::Identity());
    d2dContext_->BeginDraw();
    d2dContext_->PushAxisAlignedClip(dest, D2D1_ANTIALIAS_MODE_ALIASED);
    d2dContext_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    d2dContext_->DrawBitmap(source, &dest, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr, nullptr);
    d2dContext_->PopAxisAlignedClip();
    hr = d2dContext_->EndDraw();
    d2dContext_->SetTarget(nullptr);

    // DCompositionSurface::EndDraw fails if any wrapper still references the atlas DXGISurface.
    target.Reset();
    dxgiSurface.Reset();
    const HRESULT endHr = surface->EndDraw();
    if (FAILED(hr)) {
        logHr(IsDeviceLostHr(hr) ? L"surface EndDraw (device lost)" : L"surface EndDraw", hr);
        return false;
    }
    if (FAILED(endHr)) {
        logHr(IsDeviceLostHr(endHr) ? L"IDCompositionSurface::EndDraw (device lost)"
                                    : L"IDCompositionSurface::EndDraw",
              endHr);
        return false;
    }
    if (commit) {
        hr = dcompDevice_->Commit();
        if (FAILED(hr)) {
            logHr(L"IDCompositionDevice::Commit", hr);
            return false;
        }
    }
    return true;
}

ID3D11Device* GraphicsDevice::GetD3DDevice() const {
    return d3dDevice_.Get();
}

ID3D11DeviceContext* GraphicsDevice::GetD3DContext() const {
    return d3dContext_.Get();
}

IDXGIDevice* GraphicsDevice::GetDXGIDevice() const {
    return dxgiDevice_.Get();
}

IDXGIFactory2* GraphicsDevice::GetDXGIFactory() const {
    return dxgiFactory_.Get();
}

ID2D1Factory1* GraphicsDevice::GetD2DFactory() const {
    return d2dFactory_.Get();
}

ID2D1Device* GraphicsDevice::GetD2DDevice() const {
    return d2dDevice_.Get();
}

ID2D1DeviceContext* GraphicsDevice::GetD2DContext() const {
    return d2dContext_.Get();
}

IDCompositionDevice* GraphicsDevice::GetDCompDevice() const {
    return dcompDevice_.Get();
}

IDCompositionDevice3* GraphicsDevice::GetDCompDevice3() const {
    return dcompDevice3_.Get();
}

} // namespace wind
