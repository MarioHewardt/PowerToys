#include "GpuZoomPresenter.h"

#include <algorithm>

using Microsoft::WRL::ComPtr;

namespace
{
    // ZoomIt avoids implicitly linking to the DirectX DLLs, so resolve the
    // entry points at runtime; a missing export simply disables the GPU path.
    using D3D11CreateDeviceFn = decltype(&D3D11CreateDevice);
    using D2D1CreateFactoryFn = HRESULT(WINAPI*)(D2D1_FACTORY_TYPE, REFIID, const D2D1_FACTORY_OPTIONS*, void**);
    using DCompositionCreateDeviceFn = decltype(&DCompositionCreateDevice);

    struct DirectXEntryPoints
    {
        D3D11CreateDeviceFn createDevice = nullptr;
        D2D1CreateFactoryFn createFactory = nullptr;
        DCompositionCreateDeviceFn createComposition = nullptr;
    };

    template<typename T>
    T LoadSystemExport(const wchar_t* dll, const char* name)
    {
        HMODULE module = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return module ? reinterpret_cast<T>(GetProcAddress(module, name)) : nullptr;
    }

    const DirectXEntryPoints& GetDirectXEntryPoints()
    {
        static const DirectXEntryPoints entryPoints = [] {
            DirectXEntryPoints result;
            result.createDevice = LoadSystemExport<D3D11CreateDeviceFn>(L"d3d11.dll", "D3D11CreateDevice");
            result.createFactory = LoadSystemExport<D2D1CreateFactoryFn>(L"d2d1.dll", "D2D1CreateFactory");
            result.createComposition = LoadSystemExport<DCompositionCreateDeviceFn>(L"dcomp.dll", "DCompositionCreateDevice");
            return result;
        }();
        return entryPoints;
    }

    D2D1_INTERPOLATION_MODE ToInterpolationMode(GpuZoomPresenter::Filter filter)
    {
        switch (filter)
        {
        case GpuZoomPresenter::Filter::Nearest:
            return D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
        case GpuZoomPresenter::Filter::Linear:
            return D2D1_INTERPOLATION_MODE_LINEAR;
        default:
            return D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC;
        }
    }

    bool IsDeviceLost(HRESULT hr)
    {
        return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
               hr == DXGI_ERROR_DEVICE_HUNG || hr == D2DERR_RECREATE_TARGET;
    }
}

void GpuZoomPresenter::SetSource(const void* bits, int width, int height, int stride)
{
    if (m_sourceBitmap && (width != m_width || height != m_height))
    {
        m_sourceBitmap.Reset();
    }
    m_bits = static_cast<const BYTE*>(bits);
    m_width = width;
    m_height = height;
    m_stride = stride;
    m_fullUploadPending = true;
    m_consecutiveFailures = 0;
}

void GpuZoomPresenter::SetOverlaySource(const void* bits, int width, int height, int stride, const RECT* dirty)
{
    m_overlayBits = static_cast<const BYTE*>(bits);
    m_overlayWidth = width;
    m_overlayHeight = height;
    m_overlayStride = stride;
    if (!m_overlayBits || width <= 0 || height <= 0 || stride < width * 4)
    {
        m_overlayBitmap.Reset();
        m_overlayUploadPending = false;
        return;
    }

    RECT update = dirty ? *dirty : RECT{ 0, 0, width, height };
    update.left = std::clamp<LONG>(update.left, 0, width);
    update.top = std::clamp<LONG>(update.top, 0, height);
    update.right = std::clamp<LONG>(update.right, 0, width);
    update.bottom = std::clamp<LONG>(update.bottom, 0, height);
    if (update.right <= update.left || update.bottom <= update.top)
    {
        return;
    }

    if (m_overlayUploadPending)
    {
        m_overlayDirtyRect.left = (std::min)(m_overlayDirtyRect.left, update.left);
        m_overlayDirtyRect.top = (std::min)(m_overlayDirtyRect.top, update.top);
        m_overlayDirtyRect.right = (std::max)(m_overlayDirtyRect.right, update.right);
        m_overlayDirtyRect.bottom = (std::max)(m_overlayDirtyRect.bottom, update.bottom);
    }
    else
    {
        m_overlayDirtyRect = update;
        m_overlayUploadPending = true;
    }
}

void GpuZoomPresenter::ReleaseSource()
{
    Hide();
    if (m_d2dContext)
    {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_overlayBitmap.Reset();
    m_swapChain.Reset();
    m_sourceBitmap.Reset();
    m_swapChainWidth = 0;
    m_swapChainHeight = 0;
    m_bits = nullptr;
    m_width = 0;
    m_height = 0;
    m_stride = 0;
    m_fullUploadPending = false;
    m_overlayBits = nullptr;
    m_overlayWidth = 0;
    m_overlayHeight = 0;
    m_overlayStride = 0;
    m_overlayUploadPending = false;
}

void GpuZoomPresenter::Hide()
{
    if (m_showing && m_dcompVisual)
    {
        m_dcompVisual->SetContent(nullptr);
        m_dcompDevice->Commit();
    }
    m_showing = false;
}

bool GpuZoomPresenter::Present(HWND hwnd, UINT targetWidth, UINT targetHeight, const D2D1_RECT_F& source,
                               const RECT* dirtySource, Filter filter)
{
    if (m_bits == nullptr || m_consecutiveFailures >= kMaxConsecutiveFailures || targetWidth == 0 ||
        targetHeight == 0)
    {
        return false;
    }
    const UINT clientWidth = targetWidth;
    const UINT clientHeight = targetHeight;

    if (!EnsureDevice(hwnd) || !EnsureSourceBitmap() || !EnsureSwapChain(clientWidth, clientHeight) ||
        !Upload(dirtySource))
    {
        HandleFailure(E_FAIL);
        return false;
    }

    if (m_overlayBits)
    {
        if (m_overlayWidth != clientWidth || m_overlayHeight != clientHeight)
        {
            HandleFailure(E_INVALIDARG);
            return false;
        }
        if (!m_overlayBitmap)
        {
            const auto properties = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            const HRESULT hr = m_d2dContext->CreateBitmap(D2D1::SizeU(clientWidth, clientHeight), nullptr, 0,
                                                           properties, &m_overlayBitmap);
            if (FAILED(hr))
            {
                HandleFailure(hr);
                return false;
            }
            m_overlayUploadPending = true;
            m_overlayDirtyRect = RECT{ 0, 0, static_cast<LONG>(clientWidth), static_cast<LONG>(clientHeight) };
        }
        if (m_overlayUploadPending)
        {
            const D2D1_RECT_U dirtyRect{
                static_cast<UINT32>(m_overlayDirtyRect.left),
                static_cast<UINT32>(m_overlayDirtyRect.top),
                static_cast<UINT32>(m_overlayDirtyRect.right),
                static_cast<UINT32>(m_overlayDirtyRect.bottom)
            };
            const BYTE* dirtyBits = m_overlayBits + m_overlayDirtyRect.top * m_overlayStride + m_overlayDirtyRect.left * 4;
            const HRESULT hr = m_overlayBitmap->CopyFromMemory(&dirtyRect, dirtyBits,
                                                                static_cast<UINT32>(m_overlayStride));
            if (FAILED(hr))
            {
                HandleFailure(hr);
                return false;
            }
            m_overlayUploadPending = false;
        }
    }

    const D2D1_RECT_F clampedSource = D2D1::RectF(
        std::clamp(source.left, 0.0f, static_cast<float>(m_width)),
        std::clamp(source.top, 0.0f, static_cast<float>(m_height)),
        std::clamp(source.right, 0.0f, static_cast<float>(m_width)),
        std::clamp(source.bottom, 0.0f, static_cast<float>(m_height)));
    if (clampedSource.right <= clampedSource.left || clampedSource.bottom <= clampedSource.top)
    {
        return false;
    }

    m_d2dContext->SetTarget(m_targetBitmap.Get());
    m_d2dContext->BeginDraw();
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->Clear(D2D1::ColorF(D2D1::ColorF::Black));
    m_d2dContext->DrawBitmap(m_sourceBitmap.Get(),
                             D2D1::RectF(0.0f, 0.0f, static_cast<float>(clientWidth), static_cast<float>(clientHeight)),
                             1.0f,
                             ToInterpolationMode(filter),
                             &clampedSource);
    if (m_overlayBitmap)
    {
        m_d2dContext->DrawBitmap(m_overlayBitmap.Get(),
                                 D2D1::RectF(0.0f, 0.0f, static_cast<float>(clientWidth), static_cast<float>(clientHeight)),
                                 1.0f,
                                 D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    }
    HRESULT hr = m_d2dContext->EndDraw();
    if (SUCCEEDED(hr))
    {
        // SyncInterval 0 on a flip-model composition swap chain never waits
        // for vblank; DWM shows the newest frame, keeping input responsive.
        hr = m_swapChain->Present(0, 0);
    }
    if (FAILED(hr))
    {
        HandleFailure(hr);
        return false;
    }

    if (!m_showing)
    {
        hr = m_dcompVisual->SetContent(m_swapChain.Get());
        if (SUCCEEDED(hr))
        {
            hr = m_dcompDevice->Commit();
        }
        if (FAILED(hr))
        {
            HandleFailure(hr);
            return false;
        }
        m_showing = true;
    }

    m_consecutiveFailures = 0;
    return true;
}

bool GpuZoomPresenter::EnsureDevice(HWND hwnd)
{
    if (m_d3dDevice && m_d3dDevice->GetDeviceRemovedReason() != S_OK)
    {
        ReleaseDevice();
    }

    if (!m_d2dContext)
    {
        const auto& entryPoints = GetDirectXEntryPoints();
        if (!entryPoints.createDevice || !entryPoints.createFactory || !entryPoints.createComposition)
        {
            return false;
        }

        // Hardware only: on WARP the CPU would do the scaling anyway, and GDI
        // is the better-tested path for that case.
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        if (FAILED(entryPoints.createDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0,
                                            D3D11_SDK_VERSION, &m_d3dDevice, nullptr, nullptr)))
        {
            return false;
        }

        ComPtr<IDXGIDevice1> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(m_d3dDevice.As(&dxgiDevice)) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&m_dxgiFactory))))
        {
            ReleaseDevice();
            return false;
        }
        dxgiDevice->SetMaximumFrameLatency(1);

        D2D1_FACTORY_OPTIONS options{};
        if (FAILED(entryPoints.createFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &options,
                                             reinterpret_cast<void**>(m_d2dFactory.GetAddressOf()))) ||
            FAILED(m_d2dFactory->CreateDevice(dxgiDevice.Get(), &m_d2dDevice)) ||
            FAILED(m_d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &m_d2dContext)) ||
            FAILED(entryPoints.createComposition(dxgiDevice.Get(), __uuidof(IDCompositionDevice),
                                                 reinterpret_cast<void**>(m_dcompDevice.GetAddressOf()))))
        {
            ReleaseDevice();
            return false;
        }

        // Work in device pixels so source and destination rectangles match
        // the GDI coordinates used by the caller.
        m_d2dContext->SetDpi(96.0f, 96.0f);
        m_d2dContext->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
        m_fullUploadPending = true;
    }

    if (m_hwnd != hwnd || !m_dcompTarget)
    {
        m_dcompVisual.Reset();
        m_dcompTarget.Reset();
        m_showing = false;

        // Topmost so the swap chain covers the window's GDI redirection
        // surface; Hide() reveals that surface again for the GDI paths.
        if (FAILED(m_dcompDevice->CreateTargetForHwnd(hwnd, TRUE, &m_dcompTarget)) ||
            FAILED(m_dcompDevice->CreateVisual(&m_dcompVisual)) ||
            FAILED(m_dcompTarget->SetRoot(m_dcompVisual.Get())) ||
            FAILED(m_dcompDevice->Commit()))
        {
            ReleaseDevice();
            return false;
        }
        m_hwnd = hwnd;
    }
    return true;
}

bool GpuZoomPresenter::EnsureSwapChain(UINT width, UINT height)
{
    if (m_swapChain && (width != m_swapChainWidth || height != m_swapChainHeight))
    {
        m_d2dContext->SetTarget(nullptr);
        m_targetBitmap.Reset();
        m_overlayBitmap.Reset();
        if (FAILED(m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)))
        {
            return false;
        }
        m_swapChainWidth = width;
        m_swapChainHeight = height;
    }

    if (!m_swapChain)
    {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = width;
        desc.Height = height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        if (FAILED(m_dxgiFactory->CreateSwapChainForComposition(m_d3dDevice.Get(), &desc, nullptr, &m_swapChain)))
        {
            return false;
        }
        m_swapChainWidth = width;
        m_swapChainHeight = height;
        // A new swap chain has to be attached to the visual again.
        Hide();
    }

    if (!m_targetBitmap)
    {
        ComPtr<IDXGISurface> surface;
        const auto properties = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surface))) ||
            FAILED(m_d2dContext->CreateBitmapFromDxgiSurface(surface.Get(), &properties, &m_targetBitmap)))
        {
            return false;
        }
    }
    return true;
}

bool GpuZoomPresenter::EnsureSourceBitmap()
{
    if (m_sourceBitmap)
    {
        return true;
    }

    const auto maxSize = m_d2dContext->GetMaximumBitmapSize();
    if (m_width <= 0 || m_height <= 0 || static_cast<UINT>(m_width) > maxSize || static_cast<UINT>(m_height) > maxSize)
    {
        return false;
    }

    // GDI leaves the alpha byte of 32bpp DIBs undefined, so ignore it.
    const auto properties = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    if (FAILED(m_d2dContext->CreateBitmap(D2D1::SizeU(m_width, m_height), nullptr, 0, &properties, &m_sourceBitmap)))
    {
        return false;
    }
    m_fullUploadPending = true;
    return true;
}

bool GpuZoomPresenter::Upload(const RECT* dirtySource)
{
    if (!m_fullUploadPending && dirtySource == nullptr)
    {
        return true;
    }

    // Make sure batched GDI drawing has reached the DIB before reading it.
    GdiFlush();

    if (m_fullUploadPending)
    {
        if (FAILED(m_sourceBitmap->CopyFromMemory(nullptr, m_bits, m_stride)))
        {
            return false;
        }
        m_fullUploadPending = false;
        return true;
    }

    const LONG left = std::clamp(dirtySource->left, 0L, static_cast<LONG>(m_width));
    const LONG top = std::clamp(dirtySource->top, 0L, static_cast<LONG>(m_height));
    const LONG right = std::clamp(dirtySource->right, 0L, static_cast<LONG>(m_width));
    const LONG bottom = std::clamp(dirtySource->bottom, 0L, static_cast<LONG>(m_height));
    if (right <= left || bottom <= top)
    {
        return true;
    }

    const D2D1_RECT_U destination = D2D1::RectU(left, top, right, bottom);
    const BYTE* origin = m_bits + static_cast<size_t>(top) * m_stride + static_cast<size_t>(left) * 4;
    return SUCCEEDED(m_sourceBitmap->CopyFromMemory(&destination, origin, m_stride));
}

void GpuZoomPresenter::HandleFailure(HRESULT hr)
{
    ++m_consecutiveFailures;
    if (IsDeviceLost(hr))
    {
        ReleaseDevice();
    }
    else
    {
        Hide();
    }
}

void GpuZoomPresenter::ReleaseDevice()
{
    if (m_showing && m_dcompVisual)
    {
        m_dcompVisual->SetContent(nullptr);
        m_dcompDevice->Commit();
    }
    m_showing = false;
    if (m_d2dContext)
    {
        m_d2dContext->SetTarget(nullptr);
    }
    m_targetBitmap.Reset();
    m_overlayBitmap.Reset();
    m_sourceBitmap.Reset();
    m_swapChain.Reset();
    m_dcompVisual.Reset();
    m_dcompTarget.Reset();
    m_dcompDevice.Reset();
    m_d2dContext.Reset();
    m_d2dDevice.Reset();
    m_d2dFactory.Reset();
    m_dxgiFactory.Reset();
    m_d3dDevice.Reset();
    m_hwnd = nullptr;
    m_swapChainWidth = 0;
    m_swapChainHeight = 0;
    m_fullUploadPending = m_bits != nullptr;
    m_overlayUploadPending = m_overlayBits != nullptr;
    if (m_overlayUploadPending)
    {
        m_overlayDirtyRect = RECT{ 0, 0, m_overlayWidth, m_overlayHeight };
    }
}
