#include "capture/DesktopDuplicator.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <format>

#include "core/Clock.h"
#include "core/Log.h"

namespace orbit::capture {


Result<std::unique_ptr<DesktopDuplicator>> DesktopDuplicator::Create(ID3D11Device* device,
                                                                     const platform::OutputLocation& output) {
    std::unique_ptr<DesktopDuplicator> d(new DesktopDuplicator());
    d->device_ = device;
    device->GetImmediateContext(&d->context_);

    LARGE_INTEGER freq{};
    ::QueryPerformanceFrequency(&freq);
    d->qpcFrequency_ = freq.QuadPart > 0 ? freq.QuadPart : 1;

    // Prefer DuplicateOutput1 (explicit BGRA format, works for DPI-aware
    // processes and HDR outputs, which are tone-mapped to SDR BGRA by DWM).
    HRESULT hr = E_NOINTERFACE;
    ComPtr<IDXGIOutput5> output5;
    if (SUCCEEDED(output.output.As(&output5))) {
        const DXGI_FORMAT formats[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
        hr = output5->DuplicateOutput1(device, 0, 1, formats, &d->duplication_);
    }
    if (FAILED(hr)) hr = output.output->DuplicateOutput(device, &d->duplication_);
    if (FAILED(hr)) {
        auto err = platform::HrError(hr, "DuplicateOutput");
        if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
            err.message += " (too many duplication clients, or the display is in an unsupported mode)";
        } else if (hr == E_ACCESSDENIED) {
            err.message += " (secure desktop / UAC prompt / lock screen is active)";
        }
        return std::unexpected(err);
    }
    d->duplication_->GetDesc(&d->duplDesc_);
    if (d->duplDesc_.Rotation != DXGI_MODE_ROTATION_IDENTITY && d->duplDesc_.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
        ORBIT_LOG_WARN("capture", "display rotation={} is captured unrotated (rotation support is not implemented)",
                       static_cast<int>(d->duplDesc_.Rotation));
    }
    bool recreated = false;
    ORBIT_TRY(d->EnsureTexture(d->duplDesc_.ModeDesc.Width, d->duplDesc_.ModeDesc.Height, recreated));
    ORBIT_LOG_INFO("capture", "desktop duplication started output={} size={}x{} refresh={}/{} format={}",
                   platform::WideToUtf8(output.desc.DeviceName), d->width_, d->height_,
                   d->duplDesc_.ModeDesc.RefreshRate.Numerator, d->duplDesc_.ModeDesc.RefreshRate.Denominator,
                   static_cast<int>(d->duplDesc_.ModeDesc.Format));
    return d;
}

DesktopDuplicator::~DesktopDuplicator() {
    if (frameHeld_ && duplication_) duplication_->ReleaseFrame();
}

Status DesktopDuplicator::EnsureTexture(std::uint32_t w, std::uint32_t h, bool& recreated) {
    recreated = false;
    if (desktop_ && w == width_ && h == height_) return Ok();
    auto tex = platform::CreateTexture2D(device_.Get(), w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                                         D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    if (!tex) return std::unexpected(tex.error());
    desktop_ = std::move(*tex);
    width_ = w;
    height_ = h;
    hasImage_ = false;
    recreated = true;
    return Ok();
}

Result<AcquireResult> DesktopDuplicator::Acquire(std::uint32_t timeoutMs) {
    AcquireResult result;
    if (frameHeld_) {
        duplication_->ReleaseFrame();
        frameHeld_ = false;
    }
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    const HRESULT hr = duplication_->AcquireNextFrame(timeoutMs, &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return result;
    if (FAILED(hr)) return platform::HrFail(hr, "AcquireNextFrame");
    frameHeld_ = true;

    if (info.LastPresentTime.QuadPart != 0 && resource) {
        ComPtr<ID3D11Texture2D> frameTex;
        if (FAILED(resource.As(&frameTex))) return MakeError(ErrorCode::Internal, "duplication resource is not a texture");
        D3D11_TEXTURE2D_DESC desc{};
        frameTex->GetDesc(&desc);
        bool recreated = false;
        ORBIT_TRY(EnsureTexture(desc.Width, desc.Height, recreated));
        result.sizeChanged = recreated;
        context_->CopyResource(desktop_.Get(), frameTex.Get());
        hasImage_ = true;
        result.newImage = true;
        result.presentQpcUs = info.LastPresentTime.QuadPart * 1'000'000 / qpcFrequency_;
        result.accumulatedFrames = info.AccumulatedFrames;
    }
    UpdatePointer(info, result.pointerChanged);

    // Release right away: the copy is queued on the GPU and DWM can continue.
    duplication_->ReleaseFrame();
    frameHeld_ = false;
    result.acquiredUs = NowUs();
    return result;
}

void DesktopDuplicator::UpdatePointer(const DXGI_OUTDUPL_FRAME_INFO& info, bool& changed) {
    if (info.LastMouseUpdateTime.QuadPart != 0) {
        const bool visible = info.PointerPosition.Visible != FALSE;
        if (visible != pointer_.visible || info.PointerPosition.Position.x != pointer_.x ||
            info.PointerPosition.Position.y != pointer_.y) {
            changed = true;
        }
        pointer_.visible = visible;
        pointer_.x = info.PointerPosition.Position.x;
        pointer_.y = info.PointerPosition.Position.y;
    }
    if (info.PointerShapeBufferSize == 0) return;
    shapeBuffer_.resize(info.PointerShapeBufferSize);
    UINT required = 0;
    if (FAILED(duplication_->GetFramePointerShape(static_cast<UINT>(shapeBuffer_.size()), shapeBuffer_.data(), &required,
                                                  &shapeInfo_))) {
        return;
    }
    std::uint32_t w = 0, h = 0;
    pointer_.bgra = ConvertPointerShape(shapeInfo_, shapeBuffer_.data(), required, w, h);
    pointer_.width = w;
    pointer_.height = h;
    ++pointer_.shapeVersion;
    changed = true;
}

std::vector<std::uint8_t> ConvertPointerShape(const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info, const std::uint8_t* data,
                                              std::size_t size, std::uint32_t& outWidth, std::uint32_t& outHeight) {
    outWidth = outHeight = 0;
    std::vector<std::uint8_t> out;
    if (!data || info.Width == 0 || info.Width > 512 || info.Height == 0 || info.Height > 1024) return out;

    if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        const std::uint32_t h = info.Height / 2;  // AND mask on top, XOR mask below
        if (static_cast<std::size_t>(info.Pitch) * info.Height > size || info.Pitch * 8 < info.Width) return out;
        out.assign(static_cast<std::size_t>(info.Width) * h * 4, 0);
        for (std::uint32_t y = 0; y < h; ++y) {
            for (std::uint32_t x = 0; x < info.Width; ++x) {
                const std::uint8_t bit = static_cast<std::uint8_t>(0x80 >> (x % 8));
                const bool andBit = (data[y * info.Pitch + x / 8] & bit) != 0;
                const bool xorBit = (data[(y + h) * info.Pitch + x / 8] & bit) != 0;
                std::uint8_t* px = &out[(static_cast<std::size_t>(y) * info.Width + x) * 4];
                if (!andBit) {  // opaque black or white
                    const std::uint8_t c = xorBit ? 0xFF : 0x00;
                    px[0] = px[1] = px[2] = c;
                    px[3] = 0xFF;
                } else if (xorBit) {  // screen inversion: approximate
                    px[3] = 0xC0;
                }
            }
        }
        outWidth = info.Width;
        outHeight = h;
        return out;
    }

    if (static_cast<std::size_t>(info.Pitch) * info.Height > size || info.Pitch < info.Width * 4) return out;
    out.assign(static_cast<std::size_t>(info.Width) * info.Height * 4, 0);
    for (std::uint32_t y = 0; y < info.Height; ++y) {
        const std::uint8_t* row = data + static_cast<std::size_t>(y) * info.Pitch;
        std::uint8_t* dst = &out[static_cast<std::size_t>(y) * info.Width * 4];
        std::memcpy(dst, row, static_cast<std::size_t>(info.Width) * 4);
        if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
            for (std::uint32_t x = 0; x < info.Width; ++x) {
                std::uint8_t* px = dst + x * 4;
                const bool xorMask = px[3] == 0xFF;
                const bool black = px[0] == 0 && px[1] == 0 && px[2] == 0;
                px[3] = (xorMask && black) ? 0x00 : 0xFF;
            }
        }
    }
    outWidth = info.Width;
    outHeight = info.Height;
    return out;
}

// ---------------------------------------------------------------------------

namespace {

constexpr char kCursorShader[] = R"(
Texture2D shapeTex : register(t0);
SamplerState samp : register(s0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2(id & 1, id >> 1);
    o.uv = uv;
    o.pos = float4(uv.x * 2 - 1, 1 - uv.y * 2, 0, 1);
    return o;
}
float4 PSMain(VSOut i) : SV_Target { return shapeTex.Sample(samp, i.uv); }
)";

Result<ComPtr<ID3DBlob>> Compile(const char* entry, const char* target) {
    ComPtr<ID3DBlob> code, errors;
    const HRESULT hr = ::D3DCompile(kCursorShader, sizeof(kCursorShader) - 1, "cursor.hlsl", nullptr, nullptr, entry,
                                    target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) {
        std::string msg = errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize())
                                 : std::string("D3DCompile");
        return MakeError(ErrorCode::Internal, msg, hr);
    }
    return code;
}

}  // namespace

Result<std::unique_ptr<CursorCompositor>> CursorCompositor::Create(ID3D11Device* device) {
    std::unique_ptr<CursorCompositor> c(new CursorCompositor());
    c->device_ = device;
    device->GetImmediateContext(&c->context_);
    auto vsCode = Compile("VSMain", "vs_5_0");
    if (!vsCode) return std::unexpected(vsCode.error());
    auto psCode = Compile("PSMain", "ps_5_0");
    if (!psCode) return std::unexpected(psCode.error());
    ORBIT_HR(device->CreateVertexShader((*vsCode)->GetBufferPointer(), (*vsCode)->GetBufferSize(), nullptr, &c->vs_),
             "CreateVertexShader");
    ORBIT_HR(device->CreatePixelShader((*psCode)->GetBufferPointer(), (*psCode)->GetBufferSize(), nullptr, &c->ps_),
             "CreatePixelShader");

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ORBIT_HR(device->CreateSamplerState(&sd, &c->sampler_), "CreateSamplerState");

    D3D11_BLEND_DESC bd{};
    auto& rt = bd.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ONE;
    rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ORBIT_HR(device->CreateBlendState(&bd, &c->blend_), "CreateBlendState");

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    ORBIT_HR(device->CreateRasterizerState(&rd, &c->raster_), "CreateRasterizerState");
    return c;
}

Status CursorCompositor::Draw(ID3D11Texture2D* target, const PointerState& pointer) {
    if (!pointer.visible || pointer.bgra.empty() || pointer.width == 0) return Ok();

    if (uploadedVersion_ != pointer.shapeVersion || !shapeTexture_) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = pointer.width;
        desc.Height = pointer.height;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{pointer.bgra.data(), pointer.width * 4, 0};
        shapeTexture_.Reset();
        shapeView_.Reset();
        ORBIT_HR(device_->CreateTexture2D(&desc, &init, &shapeTexture_), "CreateTexture2D(cursor)");
        ORBIT_HR(device_->CreateShaderResourceView(shapeTexture_.Get(), nullptr, &shapeView_), "CreateSRV(cursor)");
        uploadedVersion_ = pointer.shapeVersion;
    }
    if (rtvTexture_.Get() != target) {
        rtv_.Reset();
        ORBIT_HR(device_->CreateRenderTargetView(target, nullptr, &rtv_), "CreateRenderTargetView(composite)");
        rtvTexture_ = target;
    }

    // The viewport *is* the cursor rectangle; D3D clips it against the target.
    const D3D11_VIEWPORT vp{static_cast<float>(pointer.x), static_cast<float>(pointer.y),
                            static_cast<float>(pointer.width), static_cast<float>(pointer.height), 0.0f, 1.0f};
    auto* ctx = context_.Get();
    ID3D11RenderTargetView* rtv = rtv_.Get();
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->OMSetBlendState(blend_.Get(), nullptr, 0xFFFFFFFF);
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(raster_.Get());
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(vs_.Get(), nullptr, 0);
    ctx->PSSetShader(ps_.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srv = shapeView_.Get();
    ctx->PSSetShaderResources(0, 1, &srv);
    ID3D11SamplerState* s = sampler_.Get();
    ctx->PSSetSamplers(0, 1, &s);
    ctx->Draw(4, 0);

    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    return Ok();
}

}  // namespace orbit::capture
