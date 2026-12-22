#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "core/Result.h"
#include "platform/D3D11.h"

namespace orbit::capture {

using platform::ComPtr;

struct PointerState {
    bool visible = false;
    std::int32_t x = 0, y = 0;      // top-left of the shape, desktop-texture coordinates
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> bgra;  // shape converted to straight-alpha BGRA (width*height*4)
    std::uint64_t shapeVersion = 0;  // increments whenever `bgra` changes
};

struct AcquireResult {
    bool newImage = false;       // desktop image changed since last acquire
    bool pointerChanged = false; // position, visibility or shape changed
    bool sizeChanged = false;    // desktop texture was re-created with a new size
    std::int64_t presentQpcUs = 0;  // DXGI LastPresentTime converted to microseconds (0 if none)
    std::int64_t acquiredUs = 0;    // NowUs() after the GPU copy was queued
    std::uint32_t accumulatedFrames = 0;
};

// DXGI Desktop Duplication for one output. Keeps the latest desktop image in a
// GPU texture owned by this object (the duplication surface is released
// immediately so DWM is never blocked). No GPU->CPU copy happens here.
class DesktopDuplicator {
public:
    // `device` must have been created on `output.adapter`.
    static Result<std::unique_ptr<DesktopDuplicator>> Create(ID3D11Device* device,
                                                            const platform::OutputLocation& output);
    ~DesktopDuplicator();
    DesktopDuplicator(const DesktopDuplicator&) = delete;
    DesktopDuplicator& operator=(const DesktopDuplicator&) = delete;

    // Waits up to timeoutMs for a new frame. Returns Timeout errors as a
    // successful result with newImage == false. ErrorCode::AccessLost means the
    // caller must destroy and re-create the duplicator (mode change, UAC/secure
    // desktop, fullscreen exclusive app, display disconnected...).
    [[nodiscard]] Result<AcquireResult> Acquire(std::uint32_t timeoutMs);

    [[nodiscard]] ID3D11Texture2D* Texture() const noexcept { return desktop_.Get(); }
    [[nodiscard]] std::uint32_t Width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t Height() const noexcept { return height_; }
    [[nodiscard]] const PointerState& Pointer() const noexcept { return pointer_; }
    [[nodiscard]] bool HasImage() const noexcept { return hasImage_; }

private:
    DesktopDuplicator() = default;
    Status EnsureTexture(std::uint32_t w, std::uint32_t h, bool& recreated);
    void UpdatePointer(const DXGI_OUTDUPL_FRAME_INFO& info, bool& changed);

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGIOutputDuplication> duplication_;
    ComPtr<ID3D11Texture2D> desktop_;
    DXGI_OUTDUPL_DESC duplDesc_{};
    std::uint32_t width_ = 0, height_ = 0;
    bool hasImage_ = false;
    bool frameHeld_ = false;
    PointerState pointer_;
    std::vector<std::uint8_t> shapeBuffer_;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo_{};
    std::int64_t qpcFrequency_ = 1;
};

// Converts a DXGI pointer shape to straight-alpha BGRA. Exposed for unit tests.
// Monochrome "invert" pixels are approximated (drawn as semi-opaque black).
[[nodiscard]] std::vector<std::uint8_t> ConvertPointerShape(const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info,
                                                            const std::uint8_t* data, std::size_t size,
                                                            std::uint32_t& outWidth, std::uint32_t& outHeight);

// Draws the pointer onto a BGRA render-target texture with alpha blending.
class CursorCompositor {
public:
    static Result<std::unique_ptr<CursorCompositor>> Create(ID3D11Device* device);
    [[nodiscard]] Status Draw(ID3D11Texture2D* target, const PointerState& pointer);

private:
    CursorCompositor() = default;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11SamplerState> sampler_;
    ComPtr<ID3D11BlendState> blend_;
    ComPtr<ID3D11RasterizerState> raster_;
    ComPtr<ID3D11Texture2D> shapeTexture_;
    ComPtr<ID3D11ShaderResourceView> shapeView_;
    std::uint64_t uploadedVersion_ = 0;
    ComPtr<ID3D11Texture2D> rtvTexture_;
    ComPtr<ID3D11RenderTargetView> rtv_;
};

}  // namespace orbit::capture
