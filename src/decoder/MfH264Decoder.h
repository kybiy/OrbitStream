#pragma once

#include <d3d11.h>
#include <mfidl.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/CodecNegotiation.h"
#include "core/Config.h"
#include "core/Result.h"
#include "platform/Win32.h"

namespace orbit::decoder {

using platform::ComPtr;

// A decoded picture that stays on the GPU. `sample` keeps the decoder's
// texture-array slot alive until the frame has been rendered.
struct DecodedFrame {
    ComPtr<IMFSample> sample;
    ComPtr<ID3D11Texture2D> texture;  // NV12, usually a texture array owned by the decoder
    UINT subresource = 0;             // array slice
    std::uint32_t width = 0, height = 0;  // visible area (cropped, e.g. 1920x1080 inside 1920x1088)
    std::int64_t timestampUs = 0;
};

enum class DecodeBackend : std::uint8_t { Hardware = 0, Software = 1 };

// True when the GPU video engine has a DXVA decoder profile for `codec` (8-bit 4:2:0 NV12 output).
[[nodiscard]] bool HasDxvaDecodeProfile(ID3D11Device* device, VideoCodec codec);
// Codecs this PC decodes in HARDWARE: DXVA profile present AND a D3D11-aware Media Foundation decoder accepts it.
// H.264 is always reported (software fallback keeps it playable); HEVC / AV1 only with confirmed hardware.
[[nodiscard]] std::uint8_t ProbeHardwareDecodeMask(ID3D11Device* device);

// H.264 decoding with the Windows Media Foundation H.264 decoder (part of Windows; no
// additional codec is shipped).
//   Hardware: D3D11/DXVA mode - pictures are decoded by the GPU video engine straight
//             into D3D11 textures (preferred).
//   Software: R4 fallback for GPUs/drivers without DXVA H.264 (older integrated graphics).
//             The same decoder runs on the CPU and each picture is uploaded to an NV12
//             texture, so rendering is unchanged. Higher CPU use; the UI says so clearly.
class MfH264Decoder {
public:
    static Result<std::unique_ptr<MfH264Decoder>> Create(ID3D11Device* device, bool allowSoftwareFallback = false,
                                                         bool forceSoftware = false, VideoCodec codec = VideoCodec::H264);
    ~MfH264Decoder();
    MfH264Decoder(const MfH264Decoder&) = delete;
    MfH264Decoder& operator=(const MfH264Decoder&) = delete;

    // Feeds one Annex-B access unit and appends any pictures that became available.
    [[nodiscard]] Status Decode(const std::uint8_t* data, std::size_t size, std::int64_t timestampUs,
                                std::vector<DecodedFrame>& out);

    // Discards decoder state after a bitstream discontinuity (dropped frames).
    // The next input must be a keyframe.
    [[nodiscard]] Status Flush();

    [[nodiscard]] DecodeBackend Backend() const noexcept { return backend_; }
    [[nodiscard]] VideoCodec Codec() const noexcept { return codec_; }
    // Why the hardware path is not used (empty while hardware decoding is active).
    [[nodiscard]] const std::string& FallbackReason() const noexcept { return fallbackReason_; }

private:
    // R8.1: Media Foundation must stay started for as long as a decoder lives. The DXVA MFTs recycle their output
    // samples on MF work queues, which only run after MFStartup; without it the sample pool drains after ~240 frames
    // and ProcessOutput blocks forever. MFStartup is reference counted, so this is safe next to the Client's own call.
    struct MfRuntime {
        MfRuntime();
        ~MfRuntime();
        MfRuntime(const MfRuntime&) = delete;
        MfRuntime& operator=(const MfRuntime&) = delete;
        HRESULT hr = E_FAIL;
    };
    MfH264Decoder() = default;
    static Result<std::unique_ptr<MfH264Decoder>> CreateHardware(ID3D11Device* device, VideoCodec codec = VideoCodec::H264);
    static Result<std::unique_ptr<MfH264Decoder>> CreateSoftware(ID3D11Device* device);
    Status ConfigureInput();
    Status NegotiateOutputType();
    Status DrainOutput(std::vector<DecodedFrame>& out);
    Status UploadSoftwareFrame(IMFSample* sample, DecodedFrame& out);

    MfRuntime mf_;  // first member: destroyed after the transform, the device manager and every sample
    ComPtr<IMFTransform> transform_;
    ComPtr<IMFDXGIDeviceManager> deviceManager_;
    UINT resetToken_ = 0;
    std::uint32_t width_ = 0, height_ = 0;
    bool providesSamples_ = true;

    DecodeBackend backend_ = DecodeBackend::Hardware;
    VideoCodec codec_ = VideoCodec::H264;
    std::string fallbackReason_;
    // Software path.
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IMFSample> outSample_;
    DWORD outBufferSize_ = 0;
    std::uint32_t alignedW_ = 0, alignedH_ = 0;
    LONG stride_ = 0;
    ComPtr<ID3D11Texture2D> staging_;
    ComPtr<ID3D11Texture2D> ring_[3];
    std::uint32_t ringIndex_ = 0, texW_ = 0, texH_ = 0;
};

}  // namespace orbit::decoder
