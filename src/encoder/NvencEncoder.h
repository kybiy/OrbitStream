#pragma once

#include <memory>
#include <string>
#include <vector>

#include "encoder/VideoEncoder.h"
#include "core/CodecNegotiation.h"
#include "platform/Win32.h"

namespace orbit::encoder {

struct NvencCodecCaps {
    VideoCodec codec{};
    bool supported = false;
    std::uint32_t maxWidth = 0;
    std::uint32_t maxHeight = 0;
    std::uint32_t maxBFrames = 0;
    bool tenBit = false;
    bool yuv444 = false;
    bool lossless = false;
    bool intraRefresh = false;
    bool asyncEncode = false;
    std::uint32_t encoderEngines = 0;
};

struct NvencProbe {
    bool libraryLoaded = false;
    std::uint32_t driverMaxApiMajor = 0, driverMaxApiMinor = 0;
    std::uint32_t headerApiMajor = 0, headerApiMinor = 0;
    bool sessionOpened = false;
    std::string error;  // why NVENC is unavailable (empty when usable)
    std::vector<NvencCodecCaps> codecs;
};

// Queries NVENC on the given device by actually opening an encode session.
// Never infers support from the GPU name.
[[nodiscard]] NvencProbe ProbeNvenc(ID3D11Device* device);
// R7.0: kCodecMask* bits of the codecs NVENC lists on this GPU (NvEncGetEncodeGUIDs); H.264 always set.
[[nodiscard]] inline std::uint8_t NvencEncodeMask(const NvencProbe& p) noexcept {
    std::uint8_t m = kCodecMaskH264;
    for (const auto& c : p.codecs) {
        if (c.supported) m = static_cast<std::uint8_t>(m | CodecMaskBit(c.codec));
    }
    return m;
}

// NVIDIA NVENC (Video Codec SDK API, loaded from the display driver's
// nvEncodeAPI64.dll at run time — no CUDA toolkit required). Synchronous,
// low-latency configuration: P-frames only, CBR, single-frame VBV, no lookahead.
class NvencEncoder final : public IVideoEncoder {
public:
    static Result<std::unique_ptr<NvencEncoder>> Create(ID3D11Device* device, const EncoderSettings& settings);
    ~NvencEncoder() override;
    NvencEncoder(const NvencEncoder&) = delete;
    NvencEncoder& operator=(const NvencEncoder&) = delete;

    [[nodiscard]] ID3D11Texture2D* InputTexture() const noexcept override;
    [[nodiscard]] Status Encode(std::uint64_t frameNumber, std::int64_t captureUs, bool forceKeyframe,
                                EncodedFrame& out) override;
    [[nodiscard]] Status SetBitrate(std::uint32_t kbps) override;
    [[nodiscard]] std::string_view Name() const noexcept override { return "NVIDIA NVENC (H.264)"; }
    [[nodiscard]] bool IsHardwareAccelerated() const noexcept override { return true; }
    [[nodiscard]] const EncoderSettings& Settings() const noexcept override { return settings_; }

private:
    struct Impl;
    explicit NvencEncoder(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
    EncoderSettings settings_;
};

}  // namespace orbit::encoder
