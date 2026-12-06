#pragma once

#include "../core/ComUtil.h"

#include <windows.h>

#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_3.h>

namespace wind {

// One shared D3D11 / D2D1 / DirectComposition stack for the whole process.
// The base device handles stay alive while idle so activation has no cold-start
// cost; fullscreen surfaces are owned by their consumers (e.g. FreezeCanvas)
// and released on deactivation, after which TrimMemory() returns VRAM.
class GraphicsDevice {
public:
    GraphicsDevice() = default;
    ~GraphicsDevice();
    GraphicsDevice(const GraphicsDevice&) = delete;
    GraphicsDevice& operator=(const GraphicsDevice&) = delete;

    bool Initialize();
    void Shutdown();
    bool RecoverFromDeviceLost();
    bool IsInitialized() const;
    void TrimMemory() const;
    bool PresentBitmapToDCompSurface(IDCompositionSurface* surface,
                                     ID2D1Bitmap1* source,
                                     UINT width,
                                     UINT height,
                                     bool commit,
                                     const wchar_t* owner) const;

    ID3D11Device* GetD3DDevice() const;
    ID3D11DeviceContext* GetD3DContext() const;
    IDXGIDevice* GetDXGIDevice() const;
    IDXGIFactory2* GetDXGIFactory() const;
    ID2D1Factory1* GetD2DFactory() const;
    ID2D1Device* GetD2DDevice() const;
    ID2D1DeviceContext* GetD2DContext() const;
    IDCompositionDevice* GetDCompDevice() const;
    IDCompositionDevice3* GetDCompDevice3() const;

private:
    bool CreateD3DDevice();

    ComPtr<ID3D11Device> d3dDevice_;
    ComPtr<ID3D11DeviceContext> d3dContext_;
    ComPtr<IDXGIDevice> dxgiDevice_;
    ComPtr<IDXGIFactory2> dxgiFactory_;
    ComPtr<ID2D1Factory1> d2dFactory_;
    ComPtr<ID2D1Device> d2dDevice_;
    ComPtr<ID2D1DeviceContext> d2dContext_;
    ComPtr<IDCompositionDevice> dcompDevice_;
    ComPtr<IDCompositionDevice3> dcompDevice3_;
    bool initialized_ = false;
};

} // namespace wind
