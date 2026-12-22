#include "platform/D3D11.h"

#include <algorithm>
#include <format>

namespace orbit::platform {

Result<D3D11Context> CreateD3D11Device(IDXGIAdapter1* adapter) {
    D3D11Context ctx;
    constexpr D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    ORBIT_HR(::D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                 levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &ctx.device,
                                 &ctx.featureLevel, &ctx.context),
             "D3D11CreateDevice");

    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(ctx.device.As(&mt))) mt->SetMultithreadProtected(TRUE);

    if (adapter) {
        ctx.adapter = adapter;
    } else {
        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> a;
        if (SUCCEEDED(ctx.device.As(&dxgiDevice)) && SUCCEEDED(dxgiDevice->GetAdapter(&a))) a.As(&ctx.adapter);
    }
    return ctx;
}

Result<D3D11Context> CreateClientD3D11Device(bool* isWarp) {
    if (isWarp) *isWarp = false;
    D3D11Context ctx;
    constexpr D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                            D3D_FEATURE_LEVEL_10_0};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                     static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &ctx.device, &ctx.featureLevel,
                                     &ctx.context);
    if (FAILED(hr)) {
        // Some drivers reject VIDEO_SUPPORT; retry without it before giving up on hardware.
        hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                 static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &ctx.device, &ctx.featureLevel,
                                 &ctx.context);
    }
    if (FAILED(hr)) {
        ORBIT_HR(::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                     static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &ctx.device,
                                     &ctx.featureLevel, &ctx.context),
                 "D3D11CreateDevice(WARP)");
        if (isWarp) *isWarp = true;
    }
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(ctx.device.As(&mt))) mt->SetMultithreadProtected(TRUE);
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> a;
    if (SUCCEEDED(ctx.device.As(&dxgiDevice)) && SUCCEEDED(dxgiDevice->GetAdapter(&a))) a.As(&ctx.adapter);
    return ctx;
}

Result<ComPtr<ID3D11Texture2D>> CreateTexture2D(ID3D11Device* device, std::uint32_t width, std::uint32_t height,
                                                DXGI_FORMAT format, UINT bindFlags, UINT miscFlags, D3D11_USAGE usage,
                                                UINT cpuAccess) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = usage;
    desc.BindFlags = bindFlags;
    desc.CPUAccessFlags = cpuAccess;
    desc.MiscFlags = miscFlags;
    ComPtr<ID3D11Texture2D> tex;
    ORBIT_HR(device->CreateTexture2D(&desc, nullptr, &tex), std::format("CreateTexture2D {}x{} fmt={}", width, height,
                                                                        static_cast<int>(format)));
    return tex;
}

std::string AdapterName(IDXGIAdapter1* adapter) {
    DXGI_ADAPTER_DESC1 desc{};
    if (!adapter || FAILED(adapter->GetDesc1(&desc))) return "<unknown adapter>";
    return WideToUtf8(desc.Description);
}

std::vector<OutputLocation> EnumerateOutputs() {
    std::vector<OutputLocation> result;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return result;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            OutputLocation loc;
            loc.adapter = adapter;
            if (FAILED(output.As(&loc.output)) || FAILED(output->GetDesc(&loc.desc))) continue;
            if (!loc.desc.AttachedToDesktop) continue;
            loc.globalIndex = static_cast<std::uint32_t>(result.size());
            result.push_back(std::move(loc));
        }
    }
    return result;
}

Result<OutputLocation> FindOutput(std::uint32_t globalIndex) {
    auto outputs = EnumerateOutputs();
    if (outputs.empty()) return MakeError(ErrorCode::Unavailable, "no display output attached to the desktop");
    if (globalIndex >= outputs.size()) {
        return MakeError(ErrorCode::InvalidArgument,
                         std::format("display index {} does not exist ({} display(s) found)", globalIndex, outputs.size()));
    }
    return std::move(outputs[globalIndex]);
}

// ---------------------------------------------------------------------------

namespace {

DXGI_COLOR_SPACE_TYPE ToDxgi(VideoProcessor::Space s) {
    return s == VideoProcessor::Space::RgbFull709 ? DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
                                                  : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
}

RECT ToRect(const Rect& r) { return RECT{r.left, r.top, r.right, r.bottom}; }

}  // namespace

Result<std::unique_ptr<VideoProcessor>> VideoProcessor::Create(ID3D11Device* device, std::uint32_t inWidth,
                                                               std::uint32_t inHeight, std::uint32_t outWidth,
                                                               std::uint32_t outHeight, std::uint32_t fps,
                                                               Space inSpace, Space outSpace) {
    std::unique_ptr<VideoProcessor> vp(new VideoProcessor());
    vp->inW_ = inWidth;
    vp->inH_ = inHeight;
    vp->outW_ = outWidth;
    vp->outH_ = outHeight;
    vp->outSpace_ = outSpace;

    ORBIT_HR(device->QueryInterface(IID_PPV_ARGS(&vp->videoDevice_)), "QueryInterface(ID3D11VideoDevice)");
    ComPtr<ID3D11DeviceContext> immediate;
    device->GetImmediateContext(&immediate);
    ORBIT_HR(immediate.As(&vp->videoContext_), "QueryInterface(ID3D11VideoContext1)");

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputWidth = inWidth;
    content.InputHeight = inHeight;
    content.OutputWidth = outWidth;
    content.OutputHeight = outHeight;
    content.InputFrameRate = {fps, 1};
    content.OutputFrameRate = {fps, 1};
    content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    ORBIT_HR(vp->videoDevice_->CreateVideoProcessorEnumerator(&content, &vp->enumerator_),
             "CreateVideoProcessorEnumerator");
    ORBIT_HR(vp->videoDevice_->CreateVideoProcessor(vp->enumerator_.Get(), 0, &vp->processor_),
             "CreateVideoProcessor");

    auto* vc = vp->videoContext_.Get();
    auto* proc = vp->processor_.Get();
    vc->VideoProcessorSetStreamColorSpace1(proc, 0, ToDxgi(inSpace));
    vc->VideoProcessorSetOutputColorSpace1(proc, ToDxgi(outSpace));
    vc->VideoProcessorSetStreamFrameFormat(proc, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    vc->VideoProcessorSetStreamAutoProcessingMode(proc, 0, FALSE);  // no driver "enhancements" — predictable latency
    vc->VideoProcessorSetStreamOutputRate(proc, 0, D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL, FALSE, nullptr);

    D3D11_VIDEO_COLOR black{};
    const bool yuvOut = outSpace == Space::YuvStudio709;
    if (yuvOut) {
        black.YCbCr = {16.0f / 255.0f, 0.5f, 0.5f, 1.0f};
    } else {
        black.RGBA = {0.0f, 0.0f, 0.0f, 1.0f};
    }
    vc->VideoProcessorSetOutputBackgroundColor(proc, yuvOut ? TRUE : FALSE, &black);
    return vp;
}

void VideoProcessor::ResetViewCache() {
    inputViews_.clear();
    outputView_.Reset();
    outputTexture_.Reset();
}

Status VideoProcessor::Blit(ID3D11Texture2D* src, UINT srcSlice, const Rect& srcRect, ID3D11Texture2D* dst,
                            const Rect& dstRect) {
    if (!src || !dst) return MakeError(ErrorCode::InvalidArgument, "VideoProcessor::Blit: null texture");

    // Output view (cached per destination texture).
    if (outputTexture_.Get() != dst) {
        outputView_.Reset();
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ORBIT_HR(videoDevice_->CreateVideoProcessorOutputView(dst, enumerator_.Get(), &ovd, &outputView_),
                 "CreateVideoProcessorOutputView");
        outputTexture_ = dst;
    }

    // Input view (cached per texture + array slice; decoders use texture arrays).
    ID3D11VideoProcessorInputView* inputView = nullptr;
    for (auto& e : inputViews_) {
        if (e.texture.Get() == src && e.slice == srcSlice) {
            inputView = e.view.Get();
            break;
        }
    }
    if (!inputView) {
        if (inputViews_.size() >= 64) inputViews_.clear();
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.ArraySlice = srcSlice;
        ComPtr<ID3D11VideoProcessorInputView> view;
        ORBIT_HR(videoDevice_->CreateVideoProcessorInputView(src, enumerator_.Get(), &ivd, &view),
                 "CreateVideoProcessorInputView");
        inputView = view.Get();
        inputViews_.push_back(InputViewEntry{src, srcSlice, std::move(view)});
    }

    auto* vc = videoContext_.Get();
    auto* proc = processor_.Get();
    const RECT s = ToRect(srcRect);
    const RECT d = ToRect(dstRect);
    D3D11_TEXTURE2D_DESC dstDesc{};
    dst->GetDesc(&dstDesc);
    const RECT target{0, 0, static_cast<LONG>(dstDesc.Width), static_cast<LONG>(dstDesc.Height)};
    vc->VideoProcessorSetStreamSourceRect(proc, 0, TRUE, &s);
    vc->VideoProcessorSetStreamDestRect(proc, 0, TRUE, &d);
    vc->VideoProcessorSetOutputTargetRect(proc, TRUE, &target);

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = inputView;
    ORBIT_HR(vc->VideoProcessorBlt(proc, outputView_.Get(), 0, 1, &stream), "VideoProcessorBlt");
    return Ok();
}

}  // namespace orbit::platform
