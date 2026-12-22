#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

//
// Presents the static zoom / drawing backing bitmap through Direct3D 11,
// Direct2D and DirectComposition. The CPU-side 32bpp DIB section remains the
// source of truth for all GDI/GDI+ drawing; only the regions that changed are
// uploaded to a GPU texture, which is then scaled into a composition swap
// chain attached to the window. This replaces a full-screen CPU StretchBlt
// (HALFTONE) per paint with a GPU draw.
//
// All methods must be called on the thread that owns the window.
//
class GpuZoomPresenter
{
public:
    enum class Filter
    {
        Nearest,
        Linear,
        HighQuality,
    };

    GpuZoomPresenter() = default;
    GpuZoomPresenter(const GpuZoomPresenter&) = delete;
    GpuZoomPresenter& operator=(const GpuZoomPresenter&) = delete;

    // Binds a top-down 32bpp DIB section as the source surface. The pixels
    // must stay valid until ReleaseSource is called.
    void SetSource(const void* bits, int width, int height, int stride);
    void SetOverlaySource(const void* bits, int width, int height, int stride, const RECT* dirty);

    // Unbinds the source, detaches the window content and frees the
    // per-session GPU surfaces. The device is retained for the next session.
    void ReleaseSource();

    bool HasSource() const { return m_bits != nullptr; }

    // True while the window shows GPU content above its GDI surface.
    bool IsShowing() const { return m_showing; }

    // Uploads dirtySource (source pixel coordinates; nullptr uploads nothing
    // unless a full upload is pending), then draws the source rectangle
    // scaled to a targetWidth x targetHeight frame at the window origin.
    // Works while the window is hidden, so the first frame can be in place
    // before it is shown. Returns false when the frame could not be
    // presented and the caller must paint with GDI instead.
    bool Present(HWND hwnd, UINT targetWidth, UINT targetHeight, const D2D1_RECT_F& source,
                 const RECT* dirtySource, Filter filter);

    // Detaches GPU content so the window's GDI surface is visible again.
    void Hide();

private:
    bool EnsureDevice(HWND hwnd);
    bool EnsureSwapChain(UINT width, UINT height);
    bool EnsureSourceBitmap();
    bool Upload(const RECT* dirtySource);
    void ReleaseDevice();
    void HandleFailure(HRESULT hr);

    Microsoft::WRL::ComPtr<ID3D11Device> m_d3dDevice;
    Microsoft::WRL::ComPtr<IDXGIFactory2> m_dxgiFactory;
    Microsoft::WRL::ComPtr<ID2D1Factory1> m_d2dFactory;
    Microsoft::WRL::ComPtr<ID2D1Device> m_d2dDevice;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<IDCompositionDevice> m_dcompDevice;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual> m_dcompVisual;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_sourceBitmap;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_overlayBitmap;

    HWND m_hwnd = nullptr;
    UINT m_swapChainWidth = 0;
    UINT m_swapChainHeight = 0;

    const BYTE* m_bits = nullptr;
    int m_width = 0;
    int m_height = 0;
    int m_stride = 0;
    bool m_fullUploadPending = false;
    const BYTE* m_overlayBits = nullptr;
    int m_overlayWidth = 0;
    int m_overlayHeight = 0;
    int m_overlayStride = 0;
    RECT m_overlayDirtyRect{};
    bool m_overlayUploadPending = false;
    bool m_showing = false;

    // Stop retrying after repeated failures (e.g. no usable GPU) so every
    // paint does not pay for a failed device creation.
    int m_consecutiveFailures = 0;
    static constexpr int kMaxConsecutiveFailures = 3;
};
