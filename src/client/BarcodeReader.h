#pragma once

#include <d3d11.h>

#include <cstdint>
#include <optional>

#include "core/Geometry.h"
#include "diagnostics/LatencyBarcode.h"
#include "platform/Win32.h"

namespace orbit::client {

// Reads the OrbitTestPattern timestamp barcode from a decoded NV12 frame.
// Measurement mode only: it copies the frame to a CPU-readable texture, which
// costs a GPU->CPU transfer and a short stall on the render thread.
class BarcodeReader {
public:
    // Returns the 40-bit pattern timestamp, or nullopt if no valid barcode is visible.
    std::optional<std::uint64_t> Read(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* frame, UINT slice,
                                      std::uint32_t frameW, std::uint32_t frameH, std::uint32_t sourceW,
                                      std::uint32_t sourceH) {
        D3D11_TEXTURE2D_DESC src{};
        frame->GetDesc(&src);
        if (src.Format != DXGI_FORMAT_NV12 || sourceW == 0 || sourceH == 0) return std::nullopt;
        if (!staging_ || stagingDesc_.Width != src.Width || stagingDesc_.Height != src.Height) {
            D3D11_TEXTURE2D_DESC d = src;
            d.ArraySize = 1;
            d.MipLevels = 1;
            d.Usage = D3D11_USAGE_STAGING;
            d.BindFlags = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            d.MiscFlags = 0;
            staging_.Reset();
            if (FAILED(device->CreateTexture2D(&d, nullptr, &staging_))) return std::nullopt;
            stagingDesc_ = d;
        }
        ctx->CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, frame, slice, nullptr);
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(ctx->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &map))) return std::nullopt;

        // Desktop -> encoded coordinates (the host letterboxes with FitPreservingAspect).
        const Rect dst = FitPreservingAspect(sourceW, sourceH, frameW, frameH);
        const double scale = static_cast<double>(dst.Width()) / sourceW;
        constexpr int B = diagnostics::LatencyBarcode::kBlockPx;
        bool blocks[diagnostics::LatencyBarcode::kBlocks]{};
        const auto* y = static_cast<const std::uint8_t*>(map.pData);
        const int cy = dst.top + static_cast<int>((B / 2) * scale);
        for (int i = 0; i < diagnostics::LatencyBarcode::kBlocks; ++i) {
            const int cx = dst.left + static_cast<int>((i * B + B / 2) * scale);
            int sum = 0;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) sum += y[static_cast<std::size_t>(cy + dy) * map.RowPitch + (cx + dx)];
            }
            blocks[i] = sum / 9 > 128;  // studio range: black ~16, white ~235
        }
        ctx->Unmap(staging_.Get(), 0);
        return diagnostics::LatencyBarcode::Decode(blocks);
    }

private:
    platform::ComPtr<ID3D11Texture2D> staging_;
    D3D11_TEXTURE2D_DESC stagingDesc_{};
};

}  // namespace orbit::client
