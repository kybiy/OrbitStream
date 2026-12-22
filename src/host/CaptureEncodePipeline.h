#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>

#include "core/Config.h"
#include "core/Result.h"
#include "core/Stats.h"
#include "encoder/VideoEncoder.h"
#include "host/CaptureHealth.h"

namespace orbit::host {

enum class CaptureSourceKind : std::uint8_t {
    DesktopDiagnostic,
    GameWindow,
};

struct CaptureEncodeOptions {
    CaptureSourceKind sourceKind = CaptureSourceKind::DesktopDiagnostic;
    std::uint32_t displayIndex = 0;
    HWND targetWindow = nullptr;
    // GameWindow mode: returns the session's current best game window (cheap; polled every
    // 250 ms). A different HWND switches capture (window recreation, launcher -> game);
    // nullptr keeps the pipeline paused. The pipeline never decides that the game ended.
    std::function<HWND()> resolveWindow;
    std::function<void(bool paused)> onCapturePaused;
    std::function<void(CaptureHealth health, const std::string& detail)> onHealthChanged;
    VideoConfig video;
    // When true a frame is encoded on every tick even if the source did not
    // change (used for encoder benchmarking; real streaming encodes on change).
    bool repeatStaticFrames = false;
};

struct PipelineStatsSnapshot {
    double captureFps = 0;        // new desktop images per second (DWM presents)
    double encodedFps = 0;
    double encodedKbps = 0;
    TimingMeter::Snapshot convertMs;      // CPU submit time: composite cursor + colour conversion
    TimingMeter::Snapshot encodeMs;       // NVENC map -> bitstream locked (includes GPU wait)
    TimingMeter::Snapshot hostLatencyMs;  // desktop image acquired -> bitstream on CPU
    std::uint64_t framesEncoded = 0;
    std::uint64_t keyframes = 0;
    std::uint64_t captureRestarts = 0;
    std::uint32_t sourceWidth = 0, sourceHeight = 0;
    std::string encoderName;
    std::string adapterName;
    // Diagnostic checkpoints (GameWindow mode).
    CaptureHealth health = CaptureHealth::WaitingFirstFrame;
    std::uint64_t framesAcquired = 0;   // new images delivered by WGC
    std::uint64_t windowSwitches = 0;   // capture target changes (recreation / launcher -> game)
    double lastFrameAgeMs = 0;
    std::uint8_t lastMaxLuma = 0, lastMeanLuma = 0;
    std::uintptr_t targetWindow = 0;
};

// Capture -> cursor compositing -> GPU colour conversion/scaling -> NVENC.
// Every stage stays on the GPU; the only CPU copy is the compressed bitstream.
class CaptureEncodePipeline {
public:
    using FrameSink = std::function<void(encoder::EncodedFrame&&)>;

    static Result<std::unique_ptr<CaptureEncodePipeline>> Create(const CaptureEncodeOptions& options);
    ~CaptureEncodePipeline();

    // Runs on the calling thread until `stop` is requested or an unrecoverable
    // error occurs. `sink` must return quickly (push into a bounded queue).
    [[nodiscard]] Status Run(std::stop_token stop, const FrameSink& sink);

    void RequestKeyframe() noexcept { keyframeRequested_.store(true, std::memory_order_relaxed); }
    void RequestBitrate(std::uint32_t kbps) noexcept { requestedBitrate_.store(kbps, std::memory_order_relaxed); }
    [[nodiscard]] PipelineStatsSnapshot Stats();

private:
    struct Impl;
    explicit CaptureEncodePipeline(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> keyframeRequested_{true};
    std::atomic<std::uint32_t> requestedBitrate_{0};
};

}  // namespace orbit::host
