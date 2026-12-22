#pragma once

#include <d3d11.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/Config.h"
#include "core/Result.h"

namespace orbit::encoder {

// One encoded access unit (Annex-B byte stream, SPS/PPS included on keyframes).
struct EncodedFrame {
    std::vector<std::uint8_t> data;
    bool keyframe = false;
    std::uint64_t frameNumber = 0;
    std::int64_t captureUs = 0;      // host clock: when the desktop image was acquired
    std::int64_t encodeStartUs = 0;  // host clock
    std::int64_t encodeEndUs = 0;    // host clock: bitstream available on CPU
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

struct EncoderSettings {
    std::uint32_t width = 1920;
    std::uint32_t height = 1080;
    std::uint32_t fps = 60;
    std::uint32_t bitrateKbps = 20'000;
    std::uint32_t keyframeIntervalFrames = 0;  // 0 = infinite GOP (IDR only on request)
    VideoCodec codec = VideoCodec::H264;
    std::uint32_t preset = 3;                  // NVENC P1 (fastest) .. P7 (best quality)
    bool intraRefresh = false;                 // R5.4.1: periodic intra-refresh (experimental, off by default)

    [[nodiscard]] static EncoderSettings FromVideoConfig(const VideoConfig& v) {
        EncoderSettings s;
        s.width = v.width;
        s.height = v.height;
        s.fps = v.fps;
        s.bitrateKbps = v.bitrateKbps;
        s.keyframeIntervalFrames = v.keyframeIntervalFrames;
        s.codec = v.codec;
        s.intraRefresh = v.nvencIntraRefresh;
        return s;
    }
};

// Hardware encoder fed from a GPU texture owned by the encoder.
// Usage per frame: write NV12 into InputTexture() on the same D3D11 device,
// then call Encode(). Implementations never fall back to software silently.
class IVideoEncoder {
public:
    virtual ~IVideoEncoder() = default;
    [[nodiscard]] virtual ID3D11Texture2D* InputTexture() const noexcept = 0;
    [[nodiscard]] virtual Status Encode(std::uint64_t frameNumber, std::int64_t captureUs, bool forceKeyframe,
                                        EncodedFrame& out) = 0;
    [[nodiscard]] virtual Status SetBitrate(std::uint32_t kbps) = 0;
    [[nodiscard]] virtual std::string_view Name() const noexcept = 0;
    [[nodiscard]] virtual bool IsHardwareAccelerated() const noexcept = 0;
    [[nodiscard]] virtual const EncoderSettings& Settings() const noexcept = 0;
};

}  // namespace orbit::encoder
