#pragma once

#include <d3d11_4.h>
#include <dxgi1_6.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/Geometry.h"
#include "core/Result.h"
#include "platform/Win32.h"

namespace orbit::platform {

struct D3D11Context {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL featureLevel{};
};

// Creates a hardware device with BGRA + video support on the given adapter
// (or the default adapter when null) and enables multithread protection,
// because Media Foundation / NVENC may touch the device from other threads.
[[nodiscard]] Result<D3D11Context> CreateD3D11Device(IDXGIAdapter1* adapter);

// Client device (R4): hardware device accepting feature levels 11_1..10_0 so older GPUs
// (e.g. 3rd-gen Intel HD Graphics) can run the Client, then WARP (software rasteriser) as a
// last resort so the interface still opens and can explain the problem. `isWarp` reports it.
[[nodiscard]] Result<D3D11Context> CreateClientD3D11Device(bool* isWarp);

[[nodiscard]] Result<ComPtr<ID3D11Texture2D>> CreateTexture2D(ID3D11Device* device, std::uint32_t width,
                                                              std::uint32_t height, DXGI_FORMAT format, UINT bindFlags,
                                                              UINT miscFlags = 0, D3D11_USAGE usage = D3D11_USAGE_DEFAULT,
                                                              UINT cpuAccess = 0);

[[nodiscard]] std::string AdapterName(IDXGIAdapter1* adapter);

// Located output (monitor) together with the adapter driving it.
struct OutputLocation {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput1> output;
    DXGI_OUTPUT_DESC desc{};
    std::uint32_t globalIndex = 0;
};
[[nodiscard]] std::vector<OutputLocation> EnumerateOutputs();
[[nodiscard]] Result<OutputLocation> FindOutput(std::uint32_t globalIndex);

// GPU colour conversion + scaling using the fixed-function D3D11 video
// processor (runs on the GPU's video engine path; no shaders, no CPU copies).
class VideoProcessor {
public:
    enum class Space { RgbFull709, YuvStudio709 };

    static Result<std::unique_ptr<VideoProcessor>> Create(ID3D11Device* device, std::uint32_t inWidth,
                                                          std::uint32_t inHeight, std::uint32_t outWidth,
                                                          std::uint32_t outHeight, std::uint32_t fps, Space inSpace,
                                                          Space outSpace);

    // Converts `src` (array slice `srcSlice`) into `dst`, scaling srcRect into
    // dstRect; the rest of dst is filled with black.
    [[nodiscard]] Status Blit(ID3D11Texture2D* src, UINT srcSlice, const Rect& srcRect, ID3D11Texture2D* dst,
                              const Rect& dstRect);

    // Drops cached views (call after swap-chain ResizeBuffers or when textures are recreated).
    void ResetViewCache();

    [[nodiscard]] std::uint32_t InputWidth() const noexcept { return inW_; }
    [[nodiscard]] std::uint32_t InputHeight() const noexcept { return inH_; }
    [[nodiscard]] std::uint32_t OutputWidth() const noexcept { return outW_; }
    [[nodiscard]] std::uint32_t OutputHeight() const noexcept { return outH_; }

private:
    VideoProcessor() = default;

    struct InputViewEntry {
        ComPtr<ID3D11Texture2D> texture;  // owning: guarantees the cache key cannot be reused
        UINT slice;
        ComPtr<ID3D11VideoProcessorInputView> view;
    };

    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext1> videoContext_;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
    ComPtr<ID3D11VideoProcessor> processor_;
    std::vector<InputViewEntry> inputViews_;
    ComPtr<ID3D11Texture2D> outputTexture_;  // released by ResetViewCache() before ResizeBuffers
    ComPtr<ID3D11VideoProcessorOutputView> outputView_;
    std::uint32_t inW_ = 0, inH_ = 0, outW_ = 0, outH_ = 0;
    Space outSpace_ = Space::YuvStudio709;
};

}  // namespace orbit::platform
