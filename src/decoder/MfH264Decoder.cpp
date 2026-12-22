#include "decoder/MfH264Decoder.h"

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mftransform.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <cstring>
#include <format>

#include "core/Log.h"

namespace orbit::decoder {

using platform::HrFail;

namespace {

GUID SubtypeFor(VideoCodec c) {
    switch (c) {
        case VideoCodec::HEVC: return MFVideoFormat_HEVC;
        case VideoCodec::AV1: return MFVideoFormat_AV1;
        default: return MFVideoFormat_H264;
    }
}

const char* NameFor(VideoCodec c) { return c == VideoCodec::HEVC ? "HEVC" : c == VideoCodec::AV1 ? "AV1" : "H.264"; }

// HEVC / AV1 decoders are optional Windows components (HEVC / AV1 Video Extensions): find a synchronous
// D3D11-capable decoder MFT for the subtype instead of assuming one.
Result<ComPtr<IMFTransform>> CreateDecoderMft(VideoCodec c) {
    ComPtr<IMFTransform> t;
    if (c == VideoCodec::H264) {
        ORBIT_HR(::CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&t)),
                 "CoCreateInstance(H.264 decoder MFT)");
        return t;
    }
    MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, SubtypeFor(c)};
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    const HRESULT hr = ::MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                                   &in, nullptr, &acts, &count);
    HRESULT made = E_FAIL;
    for (UINT32 i = 0; i < count; ++i) {
        if (FAILED(made)) made = acts[i]->ActivateObject(IID_PPV_ARGS(&t));
        acts[i]->Release();
    }
    ::CoTaskMemFree(acts);
    if (FAILED(hr) || FAILED(made) || !t) {
        return MakeError(ErrorCode::NotSupported, std::format("no Media Foundation {} decoder is installed", NameFor(c)));
    }
    return t;
}

const GUID& DxvaProfileFor(VideoCodec c) {
    switch (c) {
        case VideoCodec::HEVC: return D3D11_DECODER_PROFILE_HEVC_VLD_MAIN;
        case VideoCodec::AV1: return D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0;
        default: return D3D11_DECODER_PROFILE_H264_VLD_NOFGT;
    }
}

}  // namespace

bool HasDxvaDecodeProfile(ID3D11Device* device, VideoCodec codec) {
    if (!device) return false;
    ComPtr<ID3D11VideoDevice> video;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&video)))) return false;
    const GUID& want = DxvaProfileFor(codec);
    const UINT n = video->GetVideoDecoderProfileCount();
    for (UINT i = 0; i < n; ++i) {
        GUID g{};
        if (FAILED(video->GetVideoDecoderProfile(i, &g)) || g != want) continue;
        BOOL ok = FALSE;
        return SUCCEEDED(video->CheckVideoDecoderFormat(&g, DXGI_FORMAT_NV12, &ok)) && ok;
    }
    return false;
}

std::uint8_t ProbeHardwareDecodeMask(ID3D11Device* device) {
    std::uint8_t mask = kCodecMaskH264;
    for (VideoCodec c : {VideoCodec::HEVC, VideoCodec::AV1}) {
        if (!HasDxvaDecodeProfile(device, c)) continue;
        if (auto d = MfH264Decoder::Create(device, false, false, c); d) mask |= CodecMaskBit(c);
    }
    return mask;
}

Result<std::unique_ptr<MfH264Decoder>> MfH264Decoder::Create(ID3D11Device* device, bool allowSoftwareFallback,
                                                             bool forceSoftware, VideoCodec codec) {
    if (codec != VideoCodec::H264) {
        // R7.0: HEVC / AV1 are only negotiated with confirmed hardware decoding; there is no CPU path for them.
        return CreateHardware(device, codec);
    }
    if (!forceSoftware) {
        auto hw = CreateHardware(device);
        if (hw || !allowSoftwareFallback) return hw;
        ORBIT_LOG_WARN("decoder", "hardware H.264 decoding unavailable ({}); falling back to software decoding",
                       hw.error().Describe());
        auto sw = CreateSoftware(device);
        if (sw) (*sw)->fallbackReason_ = hw.error().message;
        return sw;
    }
    auto sw = CreateSoftware(device);
    if (sw) (*sw)->fallbackReason_ = "software decoding selected in settings";
    return sw;
}

MfH264Decoder::MfRuntime::MfRuntime() : hr(::MFStartup(MF_VERSION, MFSTARTUP_LITE)) {}
MfH264Decoder::MfRuntime::~MfRuntime() {
    if (SUCCEEDED(hr)) ::MFShutdown();
}

Status MfH264Decoder::ConfigureInput() {
    ComPtr<IMFMediaType> inType;
    ORBIT_HR(::MFCreateMediaType(&inType), "MFCreateMediaType");
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, SubtypeFor(codec_));
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (codec_ != VideoCodec::H264) {
        // R7.0: the HEVC / AV1 decoders only offer output types once the input has a frame size; the real size
        // arrives with the first sequence header (MF_E_TRANSFORM_STREAM_CHANGE renegotiates the output).
        ::MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, 1920, 1080);
        ::MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, 60, 1);
        ::MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    }
    ORBIT_HR(transform_->SetInputType(0, inType.Get(), 0), "SetInputType(video)");
    return NegotiateOutputType();
}

Result<std::unique_ptr<MfH264Decoder>> MfH264Decoder::CreateSoftware(ID3D11Device* device) {
    std::unique_ptr<MfH264Decoder> d(new MfH264Decoder());
    ORBIT_HR(d->mf_.hr, "MFStartup");
    d->backend_ = DecodeBackend::Software;
    d->device_ = device;
    device->GetImmediateContext(&d->context_);
    ORBIT_HR(::CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d->transform_)),
             "CoCreateInstance(H.264 decoder MFT)");
    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(d->transform_->GetAttributes(&attrs))) attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    ComPtr<ICodecAPI> codecApi;
    if (SUCCEEDED(d->transform_.As(&codecApi))) {
        VARIANT v{};
        v.vt = VT_UI4;
        v.ulVal = TRUE;
        codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        v.ulVal = FALSE;
        codecApi->SetValue(&CODECAPI_AVDecVideoAcceleration_H264, &v);
    }
    ORBIT_TRY(d->ConfigureInput());
    d->transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    d->transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    ORBIT_LOG_INFO("decoder", "Media Foundation H.264 decoder ready (SOFTWARE decoding on the CPU, low-latency mode)");
    return d;
}

Result<std::unique_ptr<MfH264Decoder>> MfH264Decoder::CreateHardware(ID3D11Device* device, VideoCodec codec) {
    std::unique_ptr<MfH264Decoder> d(new MfH264Decoder());
    ORBIT_HR(d->mf_.hr, "MFStartup");
    d->backend_ = DecodeBackend::Hardware;
    d->codec_ = codec;
    if (codec != VideoCodec::H264 && !HasDxvaDecodeProfile(device, codec)) {
        return MakeError(ErrorCode::NotSupported, std::format("this GPU has no DXVA {} decoder profile", NameFor(codec)));
    }
    auto mft = CreateDecoderMft(codec);
    if (!mft) return std::unexpected(mft.error());
    d->transform_ = std::move(*mft);

    ComPtr<IMFAttributes> attrs;
    ORBIT_HR(d->transform_->GetAttributes(&attrs), "IMFTransform::GetAttributes");
    UINT32 d3d11Aware = 0;
    if (FAILED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11Aware)) || !d3d11Aware) {
        return MakeError(ErrorCode::NotSupported, std::format("the Media Foundation {} decoder is not D3D11-aware on this system", NameFor(codec)));
    }
    attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    if (codec == VideoCodec::H264) attrs->SetUINT32(CODECAPI_AVDecVideoAcceleration_H264, TRUE);

    ComPtr<ICodecAPI> codecApi;
    if (SUCCEEDED(d->transform_.As(&codecApi))) {
        VARIANT v{};
        v.vt = VT_UI4;
        v.ulVal = TRUE;
        codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &v);  // output each picture as soon as it is decoded
    }

    ORBIT_HR(::MFCreateDXGIDeviceManager(&d->resetToken_, &d->deviceManager_), "MFCreateDXGIDeviceManager");
    ORBIT_HR(d->deviceManager_->ResetDevice(device, d->resetToken_), "IMFDXGIDeviceManager::ResetDevice");
    if (const HRESULT hr = d->transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                         reinterpret_cast<ULONG_PTR>(d->deviceManager_.Get()));
        FAILED(hr)) {
        auto err = platform::HrError(hr, "MFT_MESSAGE_SET_D3D_MANAGER");
        err.code = ErrorCode::NotSupported;
        err.message += std::format(" (no hardware {} decoding available for this GPU/driver)", NameFor(codec));
        return std::unexpected(err);
    }
    ORBIT_TRY(d->ConfigureInput());

    MFT_OUTPUT_STREAM_INFO info{};
    ORBIT_HR(d->transform_->GetOutputStreamInfo(0, &info), "GetOutputStreamInfo");
    d->providesSamples_ = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    if (!d->providesSamples_) {
        return MakeError(ErrorCode::NotSupported, "decoder does not allocate D3D11 output samples (hardware path unavailable)");
    }

    d->transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    d->transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    ORBIT_LOG_INFO("decoder", "Media Foundation {} decoder ready (D3D11/DXVA, low-latency mode)", NameFor(codec));
    return d;
}

MfH264Decoder::~MfH264Decoder() {
    if (transform_) {
        transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        if (backend_ == DecodeBackend::Hardware) transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
    }
}

Status MfH264Decoder::NegotiateOutputType() {
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> type;
        const HRESULT hr = transform_->GetOutputAvailableType(0, i, &type);
        if (hr == MF_E_NO_MORE_TYPES) break;
        if (FAILED(hr)) return HrFail(hr, "GetOutputAvailableType");
        GUID subtype{};
        type->GetGUID(MF_MT_SUBTYPE, &subtype);
        if (subtype != MFVideoFormat_NV12) continue;
        ORBIT_HR(transform_->SetOutputType(0, type.Get(), 0), "SetOutputType(NV12)");

        UINT32 w = 0, h = 0;
        MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h);
        alignedW_ = w;
        alignedH_ = h;
        UINT32 strideRaw = 0;
        stride_ = SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideRaw)) ? static_cast<LONG>(strideRaw)
                                                                                : static_cast<LONG>(w);
        if (backend_ == DecodeBackend::Software) {
            MFT_OUTPUT_STREAM_INFO info{};
            if (SUCCEEDED(transform_->GetOutputStreamInfo(0, &info))) outBufferSize_ = info.cbSize;
            outSample_.Reset();
        }
        MFVideoArea aperture{};
        UINT32 blobSize = 0;
        if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&aperture), sizeof(aperture),
                                    &blobSize)) &&
            aperture.Area.cx > 0 && aperture.Area.cy > 0) {
            w = static_cast<UINT32>(aperture.Area.cx);
            h = static_cast<UINT32>(aperture.Area.cy);
        }
        width_ = w;
        height_ = h;
        if (w && h) ORBIT_LOG_INFO("decoder", "output type NV12 visible={}x{}", w, h);
        return Ok();
    }
    return MakeError(ErrorCode::NotSupported, "H.264 decoder offers no NV12 output type");
}

Status MfH264Decoder::Decode(const std::uint8_t* data, std::size_t size, std::int64_t timestampUs,
                             std::vector<DecodedFrame>& out) {
    if (!data || size == 0 || size > 64 * 1024 * 1024) return MakeError(ErrorCode::InvalidArgument, "bad access unit size");

    ComPtr<IMFMediaBuffer> buffer;
    ORBIT_HR(::MFCreateMemoryBuffer(static_cast<DWORD>(size), &buffer), "MFCreateMemoryBuffer");
    BYTE* dst = nullptr;
    ORBIT_HR(buffer->Lock(&dst, nullptr, nullptr), "IMFMediaBuffer::Lock");
    std::memcpy(dst, data, size);
    buffer->Unlock();
    buffer->SetCurrentLength(static_cast<DWORD>(size));

    ComPtr<IMFSample> sample;
    ORBIT_HR(::MFCreateSample(&sample), "MFCreateSample");
    sample->AddBuffer(buffer.Get());
    sample->SetSampleTime(timestampUs * 10);  // 100 ns units

    HRESULT hr = transform_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        ORBIT_TRY(DrainOutput(out));
        hr = transform_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) return HrFail(hr, "IMFTransform::ProcessInput");
    return DrainOutput(out);
}

Status MfH264Decoder::DrainOutput(std::vector<DecodedFrame>& out) {
    for (int guard = 0; guard < 16; ++guard) {
        MFT_OUTPUT_DATA_BUFFER output{};
        output.dwStreamID = 0;
        if (backend_ == DecodeBackend::Software) {
            if (!outSample_) {
                const DWORD size = outBufferSize_ ? outBufferSize_ : alignedW_ * alignedH_ * 3 / 2;
                ComPtr<IMFMediaBuffer> buf;
                ORBIT_HR(::MFCreateMemoryBuffer(std::max<DWORD>(size, 64), &buf), "MFCreateMemoryBuffer(output)");
                ORBIT_HR(::MFCreateSample(&outSample_), "MFCreateSample(output)");
                outSample_->AddBuffer(buf.Get());
            } else {
                ComPtr<IMFMediaBuffer> buf;
                if (SUCCEEDED(outSample_->GetBufferByIndex(0, &buf))) buf->SetCurrentLength(0);
            }
            output.pSample = outSample_.Get();
        }
        DWORD status = 0;
        const HRESULT hr = transform_->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents) output.pEvents->Release();
        if (backend_ == DecodeBackend::Software) {
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return Ok();
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                ORBIT_TRY(NegotiateOutputType());
                continue;
            }
            if (FAILED(hr)) return HrFail(hr, "IMFTransform::ProcessOutput (software)");
            DecodedFrame f;
            ORBIT_TRY(UploadSoftwareFrame(outSample_.Get(), f));
            out.push_back(std::move(f));
            continue;
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return Ok();
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (output.pSample) output.pSample->Release();
            ORBIT_TRY(NegotiateOutputType());
            continue;
        }
        if (FAILED(hr)) {
            if (output.pSample) output.pSample->Release();
            return HrFail(hr, "IMFTransform::ProcessOutput");
        }
        ComPtr<IMFSample> s;
        s.Attach(output.pSample);
        if (!s) continue;

        ComPtr<IMFMediaBuffer> mb;
        ORBIT_HR(s->GetBufferByIndex(0, &mb), "IMFSample::GetBufferByIndex");
        ComPtr<IMFDXGIBuffer> dxgi;
        if (FAILED(mb.As(&dxgi))) {
            return MakeError(ErrorCode::NotSupported, "decoder produced a system-memory frame (not hardware-accelerated)");
        }
        DecodedFrame f;
        ORBIT_HR(dxgi->GetResource(IID_PPV_ARGS(&f.texture)), "IMFDXGIBuffer::GetResource");
        dxgi->GetSubresourceIndex(&f.subresource);
        LONGLONG t = 0;
        s->GetSampleTime(&t);
        f.timestampUs = t / 10;
        f.width = width_;
        f.height = height_;
        if (f.width == 0 || f.height == 0) {
            D3D11_TEXTURE2D_DESC desc{};
            f.texture->GetDesc(&desc);
            f.width = desc.Width;
            f.height = desc.Height;
        }
        f.sample = std::move(s);
        out.push_back(std::move(f));
    }
    return Ok();
}

Status MfH264Decoder::UploadSoftwareFrame(IMFSample* sample, DecodedFrame& f) {
    const std::uint32_t w = (width_ ? width_ : alignedW_) & ~1u, h = (height_ ? height_ : alignedH_) & ~1u;
    if (!w || !h || !alignedH_) return MakeError(ErrorCode::Internal, "software decoder: unknown frame size");
    if (!staging_ || texW_ != w || texH_ != h) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        staging_.Reset();
        ORBIT_HR(device_->CreateTexture2D(&desc, nullptr, &staging_), "CreateTexture2D(NV12 staging)");
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.CPUAccessFlags = 0;
        desc.BindFlags = 0;
        for (auto& t : ring_) {
            t.Reset();
            ORBIT_HR(device_->CreateTexture2D(&desc, nullptr, &t), "CreateTexture2D(NV12 frame)");
        }
        texW_ = w;
        texH_ = h;
    }
    ComPtr<IMFMediaBuffer> mb;
    ORBIT_HR(sample->GetBufferByIndex(0, &mb), "IMFSample::GetBufferByIndex");
    BYTE* src = nullptr;
    LONG pitch = 0;
    ComPtr<IMF2DBuffer> buf2d;
    bool locked2d = false;
    if (SUCCEEDED(mb.As(&buf2d)) && SUCCEEDED(buf2d->Lock2D(&src, &pitch)) && pitch > 0) {
        locked2d = true;
    } else {
        DWORD maxLen = 0, curLen = 0;
        ORBIT_HR(mb->Lock(&src, &maxLen, &curLen), "IMFMediaBuffer::Lock");
        pitch = stride_ > 0 ? stride_ : static_cast<LONG>(alignedW_);
    }
    D3D11_MAPPED_SUBRESOURCE map{};
    const HRESULT mhr = context_->Map(staging_.Get(), 0, D3D11_MAP_WRITE, 0, &map);
    if (SUCCEEDED(mhr)) {
        auto* dst = static_cast<std::uint8_t*>(map.pData);
        for (std::uint32_t y = 0; y < h; ++y) {
            std::memcpy(dst + static_cast<std::size_t>(y) * map.RowPitch, src + static_cast<std::size_t>(y) * pitch, w);
        }
        const BYTE* srcUv = src + static_cast<std::size_t>(pitch) * alignedH_;
        std::uint8_t* dstUv = dst + static_cast<std::size_t>(map.RowPitch) * h;
        for (std::uint32_t y = 0; y < h / 2; ++y) {
            std::memcpy(dstUv + static_cast<std::size_t>(y) * map.RowPitch, srcUv + static_cast<std::size_t>(y) * pitch, w);
        }
        context_->Unmap(staging_.Get(), 0);
    }
    if (locked2d) buf2d->Unlock2D();
    else mb->Unlock();
    if (FAILED(mhr)) return HrFail(mhr, "Map(NV12 staging)");
    auto& target = ring_[ringIndex_];
    ringIndex_ = (ringIndex_ + 1) % 3;
    context_->CopyResource(target.Get(), staging_.Get());
    f.texture = target;
    f.subresource = 0;
    f.width = w;
    f.height = h;
    LONGLONG t = 0;
    sample->GetSampleTime(&t);
    f.timestampUs = t / 10;
    return Ok();
}

Status MfH264Decoder::Flush() {
    ORBIT_HR(transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0), "MFT_MESSAGE_COMMAND_FLUSH");
    transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return Ok();
}

}  // namespace orbit::decoder
