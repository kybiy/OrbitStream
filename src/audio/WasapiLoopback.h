#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

#include "core/Result.h"

namespace orbit::audio {

struct AudioDeviceInfo {
    std::wstring id;   // IMMDevice id (opaque)
    std::string name;  // friendly name
    bool isDefault = false;
};

// Render (playback) endpoints — loopback captures what they play. Microphones
// (capture endpoints) are deliberately not enumerated: out of scope.
[[nodiscard]] Result<std::vector<AudioDeviceInfo>> EnumerateRenderDevices();

struct AudioFormat {
    std::uint32_t sampleRate = 48000;
    std::uint16_t channels = 2;  // interleaved float32
};

struct AudioPacket {
    std::vector<float> samples;      // interleaved, frames * channels
    std::uint32_t frames = 0;
    std::int64_t timestampUs = 0;    // QPC-based capture time of the first frame (same clock as video)
    bool discontinuity = false;      // the engine reported a glitch / gap before this packet
    bool silent = false;             // the engine flagged the buffer as silence
};

// System-audio capture with WASAPI loopback in shared mode. The engine
// converts the mix to the requested rate / stereo float32 (AUTOCONVERTPCM).
class WasapiLoopbackCapture {
public:
    using Sink = std::function<void(AudioPacket&&)>;

    // deviceId empty = default render device.
    static Result<std::unique_ptr<WasapiLoopbackCapture>> Create(const std::wstring& deviceId, AudioFormat format);
    ~WasapiLoopbackCapture();

    // Polls the capture buffer every ~5 ms until stopped. Call on a COM (MTA) thread.
    [[nodiscard]] Status Run(std::stop_token stop, const Sink& sink);
    [[nodiscard]] const AudioFormat& Format() const noexcept { return format_; }
    [[nodiscard]] const std::string& DeviceName() const noexcept { return deviceName_; }

private:
    struct Impl;
    WasapiLoopbackCapture() = default;
    std::unique_ptr<Impl> impl_;
    AudioFormat format_;
    std::string deviceName_;
};

}  // namespace orbit::audio
