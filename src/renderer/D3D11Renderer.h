#pragma once

#include <d2d1_1.h>
#include <dwrite.h>
#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/Geometry.h"
#include "core/Result.h"
#include "platform/D3D11.h"
#include "renderer/LibraryLayout.h"

struct IWICImagingFactory;

namespace orbit::renderer {

using platform::ComPtr;

struct PresentTiming {
    std::int64_t blitUs = 0;     // CPU time to submit conversion + overlay
    std::int64_t presentUs = 0;  // CPU time spent in Present()
};

struct LibraryCardView {
    std::string id;
    std::wstring title;
};

struct LibraryCoverInput {
    std::string id;
    std::span<const std::uint8_t> pngBytes;
};

struct LibraryScreenState {
    std::wstring header;
    std::wstring badge;
    std::wstring subheader;
    std::wstring emptyMessage;
    std::wstring bannerTitle;
    std::wstring bannerDetail;
    std::wstring playLabel;
    bool isErrorBanner = false;
    bool isBusy = false;
    int selectedIndex = -1;
    int hoveredCard = -1;
    int hoveredPlay = -1;
    std::vector<LibraryCardView> cards;
};

// Win32 swap-chain renderer: converts decoded NV12 frames to the back buffer
// with the GPU video processor (letterboxed, aspect preserved), draws an
// optional Direct2D/DirectWrite text overlay, and renders the visual game
// library dashboard when idle / in GameSelection. Must be used from one thread.
class D3D11Renderer {
public:
    static Result<std::unique_ptr<D3D11Renderer>> Create(HWND hwnd, const platform::D3D11Context& d3d);
    ~D3D11Renderer();

    // Call from the render thread when the client area size changed.
    [[nodiscard]] Status Resize(std::uint32_t width, std::uint32_t height);

    // Renders `frame` (or only clears when frame == nullptr) plus overlay text.
    [[nodiscard]] Result<PresentTiming> Render(ID3D11Texture2D* frame, UINT slice, std::uint32_t frameWidth,
                                               std::uint32_t frameHeight, const std::wstring& overlay,
                                               PresentationMode mode = PresentationMode::NativeFit);

    // Decodes cover PNGs into GPU D2D bitmaps once per catalog update.
    void SetLibraryCovers(std::span<const LibraryCoverInput> covers);

    // Renders the modern game library / status / error screen using cached GPU resources.
    [[nodiscard]] Result<PresentTiming> RenderLibrary(const LibraryScreenState& state);

    // R4/R4.3 compositor: video (with chosen PresentationMode in the whole back buffer) followed by
    // arbitrary Direct2D UI drawn by `drawUi` (DIP coordinates at `dpi`), then Present.
    // Without a frame the back buffer is cleared to `clear` (linear 0..1 RGB).
    [[nodiscard]] Result<PresentTiming> Compose(ID3D11Texture2D* frame, UINT slice, std::uint32_t frameWidth,
                                                std::uint32_t frameHeight, const float clear[3], float dpi,
                                                const std::function<void(ID2D1DeviceContext*)>& drawUi,
                                                PresentationMode mode = PresentationMode::NativeFit,
                                                std::uint32_t activeSourceWidth = 0,
                                                std::uint32_t activeSourceHeight = 0);
    // Decodes PNG/JPEG bytes into a bitmap usable with this renderer's device context.
    [[nodiscard]] ComPtr<ID2D1Bitmap> LoadImageBitmap(std::span<const std::uint8_t> bytes) { return DecodePngToBitmap(bytes); }
    [[nodiscard]] ID2D1DeviceContext* D2D() const noexcept { return d2dContext_.Get(); }

    [[nodiscard]] std::uint32_t Width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t Height() const noexcept { return height_; }
    [[nodiscard]] bool TearingSupported() const noexcept { return tearing_; }
    // R8.1: DXGI_PRESENT_ALLOW_TEARING on the next presents (SyncInterval is always 0). Ignored where DXGI does not
    // support it: the frame then goes to the next refresh, replacing an older one that was not shown yet.
    void SetTearing(bool wanted) noexcept { tearingWanted_ = wanted; }
    [[nodiscard]] bool TearingActive() const noexcept { return tearing_ && tearingWanted_; }

private:
    D3D11Renderer() = default;
    Status CreateTargets();
    void ReleaseTargets();
    Status DrawOverlay(const std::wstring& text);
    ComPtr<ID2D1Bitmap> DecodePngToBitmap(std::span<const std::uint8_t> pngBytes);

    HWND hwnd_ = nullptr;
    platform::D3D11Context d3d_;
    ComPtr<IDXGISwapChain1> swapChain_;
    ComPtr<ID3D11RenderTargetView> backBufferRtv_;
    std::unique_ptr<platform::VideoProcessor> processor_;
    std::uint32_t procInW_ = 0, procInH_ = 0;
    std::uint32_t width_ = 0, height_ = 0;
    bool tearing_ = false;        // supported (CheckFeatureSupport) and enabled on the swap chain
    bool tearingWanted_ = false;
    HRESULT PresentNow() noexcept { return swapChain_->Present(0, TearingActive() ? DXGI_PRESENT_ALLOW_TEARING : 0); }

    ComPtr<ID2D1Factory1> d2dFactory_;
    ComPtr<ID2D1Device> d2dDevice_;
    ComPtr<ID2D1DeviceContext> d2dContext_;
    ComPtr<ID2D1Bitmap1> d2dTarget_;
    ComPtr<ID2D1SolidColorBrush> textBrush_;
    ComPtr<ID2D1SolidColorBrush> backBrush_;
    ComPtr<ID2D1SolidColorBrush> uiBrush_;
    ComPtr<IDWriteFactory> dwFactory_;
    ComPtr<IDWriteTextFormat> textFormat_;
    ComPtr<IDWriteTextFormat> headerFormat_;
    ComPtr<IDWriteTextFormat> titleFormat_;
    ComPtr<IDWriteTextFormat> smallFormat_;
    ComPtr<IDWriteTextFormat> centerFormat_;
    ComPtr<IWICImagingFactory> wicFactory_;
    std::unordered_map<std::string, ComPtr<ID2D1Bitmap>> coverBitmaps_;
};

}  // namespace orbit::renderer
