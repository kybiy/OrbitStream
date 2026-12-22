#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <vector>

#include "audio/WasapiLoopback.h"
#include "core/Result.h"

namespace orbit::audio {

// Captures audio ONLY from an authorised game process tree using Windows 10/11
// Process Loopback (VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK).
// Never falls back to system-wide audio capture.
class ProcessLoopbackCapture {
public:
    using Sink = std::function<void(AudioPacket&&)>;

    static Result<std::unique_ptr<ProcessLoopbackCapture>> Create(std::uint32_t targetProcessId, AudioFormat format = {});
    ~ProcessLoopbackCapture();
    ProcessLoopbackCapture(const ProcessLoopbackCapture&) = delete;
    ProcessLoopbackCapture& operator=(const ProcessLoopbackCapture&) = delete;

    // Polls the capture buffer every ~5 ms until stopped. Must run on COM MTA thread.
    [[nodiscard]] Status Run(std::stop_token stop, const Sink& sink);
    [[nodiscard]] const AudioFormat& Format() const noexcept { return format_; }
    [[nodiscard]] std::uint32_t TargetPid() const noexcept { return pid_; }

private:
    struct Impl;
    ProcessLoopbackCapture() = default;
    std::unique_ptr<Impl> impl_;
    AudioFormat format_{};
    std::uint32_t pid_ = 0;
};

}  // namespace orbit::audio
