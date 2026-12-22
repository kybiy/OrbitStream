#include "renderer/D3D11Renderer.h"

#include <wincodec.h>

#include <algorithm>

#include "core/Clock.h"
#include "core/Geometry.h"
#include "core/Log.h"

namespace orbit::renderer {

using platform::HrFail;

Result<std::unique_ptr<D3D11Renderer>> D3D11Renderer::Create(HWND hwnd, const platform::D3D11Context& d3d) {
    std::unique_ptr<D3D11Renderer> r(new D3D11Renderer());
    r->hwnd_ = hwnd;
    r->d3d_ = d3d;

    RECT rc{};
    ::GetClientRect(hwnd, &rc);
    r->width_ = static_cast<std::uint32_t>(std::max<LONG>(rc.right - rc.left, 16));
    r->height_ = static_cast<std::uint32_t>(std::max<LONG>(rc.bottom - rc.top, 16));

    ComPtr<IDXGIFactory5> factory;
    ORBIT_HR(r->d3d_.adapter->GetParent(IID_PPV_ARGS(&factory)), "IDXGIAdapter::GetParent(IDXGIFactory5)");
    BOOL tearing = FALSE;
    if (SUCCEEDED(factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) {
        r->tearing_ = tearing != FALSE;
    }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = r->width_;
    desc.Height = r->height_;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 3;  // R8.1: a stream faster than the display never waits for a buffer
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Scaling = DXGI_SCALING_NONE;
    desc.Flags = r->tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    ORBIT_HR(factory->CreateSwapChainForHwnd(r->d3d_.device.Get(), hwnd, &desc, nullptr, nullptr, &r->swapChain_),
             "CreateSwapChainForHwnd");
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    // Direct2D / DirectWrite for the statistics overlay and visual game library.
    D2D1_FACTORY_OPTIONS opts{};
    ORBIT_HR(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &opts,
                                 reinterpret_cast<void**>(r->d2dFactory_.GetAddressOf())),
             "D2D1CreateFactory");
    ComPtr<IDXGIDevice> dxgiDevice;
    ORBIT_HR(r->d3d_.device.As(&dxgiDevice), "QueryInterface(IDXGIDevice)");
    ORBIT_HR(r->d2dFactory_->CreateDevice(dxgiDevice.Get(), &r->d2dDevice_), "ID2D1Factory1::CreateDevice");
    ORBIT_HR(r->d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &r->d2dContext_), "CreateDeviceContext");
    ORBIT_HR(r->d2dContext_->CreateSolidColorBrush(D2D1::ColorF(0.92f, 0.95f, 1.0f, 1.0f), &r->textBrush_), "CreateSolidColorBrush");
    ORBIT_HR(r->d2dContext_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.62f), &r->backBrush_), "CreateSolidColorBrush");
    ORBIT_HR(r->d2dContext_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &r->uiBrush_), "CreateSolidColorBrush(ui)");

    ORBIT_HR(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(r->dwFactory_.GetAddressOf())),
             "DWriteCreateFactory");
    ORBIT_HR(r->dwFactory_->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL, 14.0f, L"en-us", &r->textFormat_),
             "CreateTextFormat(mono)");
    ORBIT_HR(r->dwFactory_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL, 22.0f, L"en-us", &r->headerFormat_),
             "CreateTextFormat(header)");
    ORBIT_HR(r->dwFactory_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL, 15.0f, L"en-us", &r->titleFormat_),
             "CreateTextFormat(title)");
    ORBIT_HR(r->dwFactory_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL, 13.0f, L"en-us", &r->smallFormat_),
             "CreateTextFormat(small)");
    ORBIT_HR(r->dwFactory_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL, 14.0f, L"en-us", &r->centerFormat_),
             "CreateTextFormat(center)");
    (void)r->centerFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    (void)r->centerFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    (void)r->titleFormat_->SetTrimming(&trim, nullptr);

    (void)::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&r->wicFactory_));
    ORBIT_TRY(r->CreateTargets());
    return r;
}

D3D11Renderer::~D3D11Renderer() {
    coverBitmaps_.clear();
    ReleaseTargets();
}

Status D3D11Renderer::CreateTargets() {
    ComPtr<ID3D11Texture2D> backBuffer;
    ORBIT_HR(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer)), "IDXGISwapChain::GetBuffer");
    ORBIT_HR(d3d_.device->CreateRenderTargetView(backBuffer.Get(), nullptr, &backBufferRtv_), "CreateRenderTargetView");

    ComPtr<IDXGISurface> surface;
    ORBIT_HR(backBuffer.As(&surface), "QueryInterface(IDXGISurface)");
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                               D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    ORBIT_HR(d2dContext_->CreateBitmapFromDxgiSurface(surface.Get(), &props, &d2dTarget_), "CreateBitmapFromDxgiSurface");
    d2dContext_->SetTarget(d2dTarget_.Get());
    return Ok();
}

void D3D11Renderer::ReleaseTargets() {
    if (d2dContext_) d2dContext_->SetTarget(nullptr);
    d2dTarget_.Reset();
    backBufferRtv_.Reset();
    if (processor_) processor_->ResetViewCache();
    if (d3d_.context) {
        d3d_.context->ClearState();
        d3d_.context->Flush();
    }
}

Status D3D11Renderer::Resize(std::uint32_t width, std::uint32_t height) {
    width = std::max<std::uint32_t>(width, 16);
    height = std::max<std::uint32_t>(height, 16);
    if (width == width_ && height == height_ && d2dTarget_ && backBufferRtv_) return Ok();
    ReleaseTargets();
    const HRESULT resized = swapChain_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN,
                                                      tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    if (FAILED(resized)) {
        ORBIT_TRY(CreateTargets()); // DXGI retains the old buffers on failure
        return HrFail(resized, "IDXGISwapChain::ResizeBuffers");
    }
    processor_.reset(); // processor output dimensions belong to the previous swap chain size
    width_ = width;
    height_ = height;
    return CreateTargets();
}

ComPtr<ID2D1Bitmap> D3D11Renderer::DecodePngToBitmap(std::span<const std::uint8_t> pngBytes) {
    if (!wicFactory_ || !d2dContext_ || pngBytes.empty()) return nullptr;
    ComPtr<IWICStream> stream;
    if (FAILED(wicFactory_->CreateStream(&stream))) return nullptr;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(pngBytes.data()), static_cast<DWORD>(pngBytes.size())))) {
        return nullptr;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wicFactory_->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return nullptr;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return nullptr;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wicFactory_->CreateFormatConverter(&conv))) return nullptr;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }
    ComPtr<ID2D1Bitmap> bmp;
    if (FAILED(d2dContext_->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &bmp))) return nullptr;
    return bmp;
}

void D3D11Renderer::SetLibraryCovers(std::span<const LibraryCoverInput> covers) {
    coverBitmaps_.clear();
    for (const auto& c : covers) {
        if (c.pngBytes.empty()) continue;
        if (auto bmp = DecodePngToBitmap(c.pngBytes)) {
            coverBitmaps_.emplace(c.id, std::move(bmp));
        }
    }
}

Result<PresentTiming> D3D11Renderer::Render(ID3D11Texture2D* frame, UINT slice, std::uint32_t frameWidth,
                                            std::uint32_t frameHeight, const std::wstring& overlay,
                                            PresentationMode mode) {
    PresentTiming timing;
    StopWatch sw;
    if (frame && frameWidth && frameHeight) {
        ComPtr<ID3D11Texture2D> backBuffer;
        ORBIT_HR(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer)), "IDXGISwapChain::GetBuffer");
        if (!processor_ || procInW_ != frameWidth || procInH_ != frameHeight) {
            auto vp = platform::VideoProcessor::Create(d3d_.device.Get(), frameWidth, frameHeight, width_, height_, 60,
                                                       platform::VideoProcessor::Space::YuvStudio709,
                                                       platform::VideoProcessor::Space::RgbFull709);
            if (!vp) return std::unexpected(vp.error());
            processor_ = std::move(*vp);
            procInW_ = frameWidth;
            procInH_ = frameHeight;
        }
        const auto rects = ComputePresentationRects(frameWidth, frameHeight, width_, height_, mode);
        if (rects.hasLetterbox && backBufferRtv_) {
            const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            d3d_.context->ClearRenderTargetView(backBufferRtv_.Get(), black);
        }
        ORBIT_TRY(processor_->Blit(frame, slice, rects.src, backBuffer.Get(), rects.dst));
    } else if (backBufferRtv_) {
        const float color[4] = {0.043f, 0.059f, 0.098f, 1.0f};
        d3d_.context->ClearRenderTargetView(backBufferRtv_.Get(), color);
    }
    if (!overlay.empty()) ORBIT_TRY(DrawOverlay(overlay));
    timing.blitUs = sw.ElapsedUs();

    sw.Reset();
    const HRESULT hr = PresentNow();
    timing.presentUs = sw.ElapsedUs();
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) return HrFail(hr, "Present");
    if (FAILED(hr) && hr != DXGI_STATUS_OCCLUDED) return HrFail(hr, "Present");
    return timing;
}

Result<PresentTiming> D3D11Renderer::Compose(ID3D11Texture2D* frame, UINT slice, std::uint32_t frameWidth,
                                             std::uint32_t frameHeight, const float clear[3], float dpi,
                                             const std::function<void(ID2D1DeviceContext*)>& drawUi,
                                             PresentationMode mode, std::uint32_t activeSourceWidth,
                                             std::uint32_t activeSourceHeight) {
    PresentTiming timing;
    StopWatch sw;
    if (frame && frameWidth && frameHeight) {
        ComPtr<ID3D11Texture2D> backBuffer;
        ORBIT_HR(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer)), "IDXGISwapChain::GetBuffer");
        if (!processor_ || procInW_ != frameWidth || procInH_ != frameHeight) {
            auto vp = platform::VideoProcessor::Create(d3d_.device.Get(), frameWidth, frameHeight, width_, height_, 60,
                                                       platform::VideoProcessor::Space::YuvStudio709,
                                                       platform::VideoProcessor::Space::RgbFull709);
            if (!vp) return std::unexpected(vp.error());
            processor_ = std::move(*vp);
            procInW_ = frameWidth;
            procInH_ = frameHeight;
        }
        const auto rects = ComputeUnwrappedPresentationRects(activeSourceWidth, activeSourceHeight,
                                                             frameWidth, frameHeight, width_, height_, mode);
        if (rects.hasLetterbox && backBufferRtv_) {
            const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            d3d_.context->ClearRenderTargetView(backBufferRtv_.Get(), black);
        }
        ORBIT_TRY(processor_->Blit(frame, slice, rects.src, backBuffer.Get(), rects.dst));
    } else if (backBufferRtv_) {
        const float color[4] = {clear[0], clear[1], clear[2], 1.0f};
        d3d_.context->ClearRenderTargetView(backBufferRtv_.Get(), color);
    }
    if (drawUi && d2dContext_) {
        d2dContext_->SetDpi(dpi, dpi);
        d2dContext_->BeginDraw();
        d2dContext_->SetTransform(D2D1::Matrix3x2F::Identity());
        drawUi(d2dContext_.Get());
        const HRESULT dhr = d2dContext_->EndDraw();
        d2dContext_->SetDpi(96.0f, 96.0f);
        if (FAILED(dhr)) return HrFail(dhr, "ID2D1DeviceContext::EndDraw");
    }
    timing.blitUs = sw.ElapsedUs();
    sw.Reset();
    const HRESULT hr = PresentNow();
    timing.presentUs = sw.ElapsedUs();
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) return HrFail(hr, "Present");
    if (FAILED(hr) && hr != DXGI_STATUS_OCCLUDED) return HrFail(hr, "Present");
    return timing;
}

Result<PresentTiming> D3D11Renderer::RenderLibrary(const LibraryScreenState& state) {
    PresentTiming timing;
    StopWatch sw;
    if (backBufferRtv_) {
        const float bg[4] = {0.043f, 0.059f, 0.098f, 1.0f};  // #0B0F19
        d3d_.context->ClearRenderTargetView(backBufferRtv_.Get(), bg);
    }

    const float vw = static_cast<float>(width_);
    const float vh = static_cast<float>(height_);
    const bool hasBanner = !state.bannerTitle.empty() || !state.bannerDetail.empty();
    const float topOffset = hasBanner ? 172.0f : 104.0f;
    const auto grid = ComputeLibraryGrid(width_, height_, state.cards.size(), topOffset);

    d2dContext_->BeginDraw();

    // Header
    uiBrush_->SetColor(D2D1::ColorF(0.95f, 0.97f, 1.0f, 1.0f));
    d2dContext_->DrawText(state.header.c_str(), static_cast<UINT32>(state.header.size()), headerFormat_.Get(),
                          D2D1::RectF(28.0f, 20.0f, std::max(300.0f, vw - 250.0f), 52.0f), uiBrush_.Get());
    uiBrush_->SetColor(D2D1::ColorF(0.62f, 0.69f, 0.80f, 1.0f));
    d2dContext_->DrawText(state.subheader.c_str(), static_cast<UINT32>(state.subheader.size()), smallFormat_.Get(),
                          D2D1::RectF(28.0f, 52.0f, std::max(300.0f, vw - 28.0f), 78.0f), uiBrush_.Get());

    if (!state.badge.empty()) {
        const float badgeW = 210.0f;
        const D2D1_ROUNDED_RECT pill{D2D1::RectF(std::max(28.0f, vw - badgeW - 28.0f), 20.0f, vw - 28.0f, 48.0f), 12.0f, 12.0f};
        uiBrush_->SetColor(D2D1::ColorF(0.08f, 0.25f, 0.18f, 0.9f));
        d2dContext_->FillRoundedRectangle(pill, uiBrush_.Get());
        uiBrush_->SetColor(D2D1::ColorF(0.24f, 0.78f, 0.52f, 0.9f));
        d2dContext_->DrawRoundedRectangle(pill, uiBrush_.Get(), 1.2f);
        uiBrush_->SetColor(D2D1::ColorF(0.84f, 0.98f, 0.90f, 1.0f));
        d2dContext_->DrawText(state.badge.c_str(), static_cast<UINT32>(state.badge.size()), centerFormat_.Get(),
                              pill.rect, uiBrush_.Get());
    }

    if (hasBanner) {
        const D2D1_ROUNDED_RECT bRect{D2D1::RectF(28.0f, 84.0f, std::max(320.0f, vw - 28.0f), 154.0f), 10.0f, 10.0f};
        if (state.isErrorBanner) {
            uiBrush_->SetColor(D2D1::ColorF(0.28f, 0.09f, 0.11f, 0.95f));
            d2dContext_->FillRoundedRectangle(bRect, uiBrush_.Get());
            uiBrush_->SetColor(D2D1::ColorF(0.85f, 0.30f, 0.33f, 0.95f));
        } else {
            uiBrush_->SetColor(D2D1::ColorF(0.09f, 0.16f, 0.30f, 0.95f));
            d2dContext_->FillRoundedRectangle(bRect, uiBrush_.Get());
            uiBrush_->SetColor(D2D1::ColorF(0.29f, 0.56f, 0.96f, 0.95f));
        }
        d2dContext_->DrawRoundedRectangle(bRect, uiBrush_.Get(), 1.3f);
        uiBrush_->SetColor(D2D1::ColorF(0.98f, 0.98f, 1.0f, 1.0f));
        d2dContext_->DrawText(state.bannerTitle.c_str(), static_cast<UINT32>(state.bannerTitle.size()), titleFormat_.Get(),
                              D2D1::RectF(42.0f, 92.0f, bRect.rect.right - 14.0f, 116.0f), uiBrush_.Get());
        uiBrush_->SetColor(D2D1::ColorF(0.84f, 0.88f, 0.95f, 1.0f));
        d2dContext_->DrawText(state.bannerDetail.c_str(), static_cast<UINT32>(state.bannerDetail.size()), smallFormat_.Get(),
                              D2D1::RectF(42.0f, 116.0f, bRect.rect.right - 14.0f, 148.0f), uiBrush_.Get());
    }

    if (state.cards.empty()) {
        if (!state.emptyMessage.empty()) {
            uiBrush_->SetColor(D2D1::ColorF(0.68f, 0.75f, 0.86f, 1.0f));
            d2dContext_->DrawText(state.emptyMessage.c_str(), static_cast<UINT32>(state.emptyMessage.size()), smallFormat_.Get(),
                                  D2D1::RectF(28.0f, topOffset + 12.0f, std::max(320.0f, vw - 28.0f), std::max(180.0f, vh - 28.0f)),
                                  uiBrush_.Get());
        }
    } else {
        for (int i = 0; i < static_cast<int>(grid.cards.size()); ++i) {
            const auto& r = grid.cards[static_cast<std::size_t>(i)];
            const auto& card = state.cards[static_cast<std::size_t>(i)];
            if (r.y > vh) break;

            const bool selected = (i == state.selectedIndex);
            const bool hovered = (i == state.hoveredCard);
            const bool playHover = (i == state.hoveredPlay);

            const D2D1_ROUNDED_RECT box{D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), 12.0f, 12.0f};
            uiBrush_->SetColor(hovered ? D2D1::ColorF(0.11f, 0.15f, 0.24f, 1.0f)
                                       : D2D1::ColorF(0.082f, 0.11f, 0.173f, 1.0f));
            d2dContext_->FillRoundedRectangle(box, uiBrush_.Get());
            uiBrush_->SetColor(selected ? D2D1::ColorF(0.29f, 0.56f, 0.96f, 1.0f)
                                        : (hovered ? D2D1::ColorF(0.36f, 0.48f, 0.68f, 1.0f)
                                                   : D2D1::ColorF(0.16f, 0.21f, 0.31f, 1.0f)));
            d2dContext_->DrawRoundedRectangle(box, uiBrush_.Get(), selected ? 2.0f : 1.2f);

            const D2D1_RECT_F covRect = D2D1::RectF(r.coverX, r.coverY, r.coverX + r.coverW, r.coverY + r.coverH);
            const D2D1_ROUNDED_RECT covBox{covRect, 8.0f, 8.0f};
            auto it = coverBitmaps_.find(card.id);
            if (it != coverBitmaps_.end() && it->second) {
                const D2D1_SIZE_F bmpSz = it->second->GetSize();
                const float scale = std::min(r.coverW / std::max(1.0f, bmpSz.width),
                                             r.coverH / std::max(1.0f, bmpSz.height));
                const float dw = bmpSz.width * scale;
                const float dh = bmpSz.height * scale;
                const float dx = r.coverX + (r.coverW - dw) * 0.5f;
                const float dy = r.coverY + (r.coverH - dh) * 0.5f;
                uiBrush_->SetColor(D2D1::ColorF(0.04f, 0.05f, 0.09f, 1.0f));
                d2dContext_->FillRoundedRectangle(covBox, uiBrush_.Get());
                d2dContext_->DrawBitmap(it->second.Get(), D2D1::RectF(dx, dy, dx + dw, dy + dh), 1.0f,
                                        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                uiBrush_->SetColor(D2D1::ColorF(0.11f, 0.16f, 0.27f, 1.0f));
                d2dContext_->FillRoundedRectangle(covBox, uiBrush_.Get());
                std::wstring monogram = card.title.empty() ? L"G" : card.title.substr(0, std::min<std::size_t>(2, card.title.size()));
                uiBrush_->SetColor(D2D1::ColorF(0.55f, 0.72f, 0.96f, 0.85f));
                d2dContext_->DrawText(monogram.c_str(), static_cast<UINT32>(monogram.size()), headerFormat_.Get(),
                                      covRect, uiBrush_.Get());
            }

            uiBrush_->SetColor(D2D1::ColorF(0.94f, 0.96f, 0.99f, 1.0f));
            d2dContext_->DrawText(card.title.c_str(), static_cast<UINT32>(card.title.size()), titleFormat_.Get(),
                                  D2D1::RectF(r.titleX, r.titleY, r.titleX + r.titleW, r.titleY + r.titleH), uiBrush_.Get());

            const D2D1_ROUNDED_RECT playBox{D2D1::RectF(r.playX, r.playY, r.playX + r.playW, r.playY + r.playH), 6.0f, 6.0f};
            if (state.isBusy) {
                uiBrush_->SetColor(D2D1::ColorF(0.18f, 0.23f, 0.33f, 1.0f));
            } else if (playHover) {
                uiBrush_->SetColor(D2D1::ColorF(0.28f, 0.56f, 0.98f, 1.0f));
            } else {
                uiBrush_->SetColor(D2D1::ColorF(0.18f, 0.44f, 0.86f, 1.0f));
            }
            d2dContext_->FillRoundedRectangle(playBox, uiBrush_.Get());
            uiBrush_->SetColor(D2D1::ColorF(0.98f, 0.99f, 1.0f, state.isBusy ? 0.5f : 1.0f));
            d2dContext_->DrawText(state.playLabel.c_str(), static_cast<UINT32>(state.playLabel.size()), centerFormat_.Get(),
                                  playBox.rect, uiBrush_.Get());
        }
    }

    const HRESULT d2dHr = d2dContext_->EndDraw();
    if (d2dHr == D2DERR_RECREATE_TARGET) {
        d2dTarget_.Reset();
        ORBIT_TRY(CreateTargets());
    } else if (FAILED(d2dHr)) {
        return HrFail(d2dHr, "ID2D1DeviceContext::EndDraw");
    }
    timing.blitUs = sw.ElapsedUs();

    sw.Reset();
    const HRESULT hr = PresentNow();
    timing.presentUs = sw.ElapsedUs();
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) return HrFail(hr, "Present");
    if (FAILED(hr) && hr != DXGI_STATUS_OCCLUDED) return HrFail(hr, "Present");
    return timing;
}

Status D3D11Renderer::DrawOverlay(const std::wstring& text) {
    ComPtr<IDWriteTextLayout> layout;
    ORBIT_HR(dwFactory_->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), textFormat_.Get(),
                                          static_cast<float>(width_) - 24.0f, static_cast<float>(height_) - 24.0f, &layout),
             "CreateTextLayout");
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    d2dContext_->BeginDraw();
    d2dContext_->FillRectangle(D2D1::RectF(8.0f, 8.0f, 20.0f + m.width, 20.0f + m.height), backBrush_.Get());
    d2dContext_->DrawTextLayout(D2D1::Point2F(14.0f, 14.0f), layout.Get(), textBrush_.Get());
    const HRESULT hr = d2dContext_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        d2dTarget_.Reset();
        return CreateTargets();
    }
    if (FAILED(hr)) return HrFail(hr, "ID2D1DeviceContext::EndDraw");
    return Ok();
}

}  // namespace orbit::renderer
