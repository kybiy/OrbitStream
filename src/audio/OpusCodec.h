#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "core/Result.h"

namespace orbit::audio {

inline constexpr std::uint32_t kOpusSampleRate = 48000;
inline constexpr std::uint16_t kOpusChannels = 2;
inline constexpr std::uint16_t kOpusFrameMs = 20;
inline constexpr std::size_t kOpusFrameSamplesPerChannel = 960;  // 48000 * 20ms

class OpusAudioEncoder {
public:
    static Result<std::unique_ptr<OpusAudioEncoder>> Create(std::uint32_t bitrateBps = 128000);
    ~OpusAudioEncoder();
    OpusAudioEncoder(const OpusAudioEncoder&) = delete;
    OpusAudioEncoder& operator=(const OpusAudioEncoder&) = delete;

    // Expects exactly kOpusFrameSamplesPerChannel * kOpusChannels (1920) float32 samples.
    [[nodiscard]] Result<std::vector<std::uint8_t>> Encode(std::span<const float> pcm);

private:
    struct Impl;
    OpusAudioEncoder() = default;
    std::unique_ptr<Impl> impl_;
};

class OpusAudioDecoder {
public:
    static Result<std::unique_ptr<OpusAudioDecoder>> Create();
    ~OpusAudioDecoder();
    OpusAudioDecoder(const OpusAudioDecoder&) = delete;
    OpusAudioDecoder& operator=(const OpusAudioDecoder&) = delete;

    [[nodiscard]] Result<std::vector<float>> Decode(std::span<const std::uint8_t> packet);

private:
    struct Impl;
    OpusAudioDecoder() = default;
    std::unique_ptr<Impl> impl_;
};

}  // namespace orbit::audio
