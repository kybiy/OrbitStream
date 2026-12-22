#pragma once

// R4.3 Optional Adaptive Bitrate (ABR) controller & Resource Contention diagnostics.
//
// Requirements:
// - Configurable min/max bitrate, conservative startup, hysteresis, gradual recovery, no rapid oscillation.
// - Optional manual quality lock.
// - User-visible current bitrate and clear adaptation reason.
// - Never switches physical Host display resolution during bandwidth adaptation.
// - Contention diagnostics report hypotheses only (never claim certainty without evidence).

#include <cstdint>
#include <string>
#include <string_view>

namespace orbit::net {

enum class AbrReason : std::uint8_t {
    ManualLock = 0,
    ConservativeStartup = 1,
    Stable = 2,
    QueueBackpressure = 3,
    NetworkCongestion = 4,
    GradualRecovery = 5,
    UdpLoss = 6,  // R5.4: unrecovered UDP video loss (after FEC + NACK) or loss beyond what FEC covers
};

[[nodiscard]] std::string_view ToString(AbrReason r) noexcept;

struct AbrConfig {
    bool enabled = false;           // Optional; when false, locked at maxBitrateKbps
    bool manualLock = false;        // User explicitly locked quality
    std::uint32_t minBitrateKbps = 2500;
    std::uint32_t maxBitrateKbps = 15'000;
    double startupFraction = 0.75;  // Conservative startup (75% of max, clamped >= min)
    std::uint32_t downgradeConfirmTicks = 2;
    std::uint32_t recoveryHoldTicks = 6;
    std::uint32_t postDowngradeCooldownTicks = 2;  // R5.1: prevent double-penalizing one congestion burst
    std::uint32_t maxRecoveryHoldTicks = 24;       // R5.1: anti-oscillation backoff cap near link ceiling
    std::uint32_t targetFps = 60;                  // R8.1: >= 90 scales the queue threshold (in time) and minimum step
};

// R8.1: ABR range for a stream. Below 90 fps the R5.1 floor (2.5 Mbps). From 90 fps the floor follows the pixel rate
// (8 Mbps at 1080p120, at most 10) but never takes more than 60 % of the chosen ceiling, so ABR keeps room to work.
[[nodiscard]] AbrConfig MakeAbrConfig(bool adaptive, std::uint32_t maxKbps, std::uint32_t width, std::uint32_t height,
                                      std::uint32_t fps) noexcept;

struct AbrSample {
    double rttMs = 0.0;
    double jitterMs = 0.0;
    double sendLatencyMs = 0.0;
    double encodeLatencyMs = 0.0;
    double gpuUtilPercent = 0.0;
    std::size_t sendQueueDepth = 0;
    std::uint64_t droppedQueueFullDelta = 0;
    double oldestQueuedFrameAgeMs = 0.0;  // R5.1: proactive queue-age backpressure signal
    double appQueueLatencyMs = 0.0;       // R5.1: separated application queue latency
    // R5.4: UDP-GCM feedback (all zero / false on TCP-TLS, which keeps the R5.1-R5.3 behaviour unchanged)
    bool udpActive = false;
    double udpLossPct = 0.0;                     // raw datagram loss reported by the client (before FEC/NACK)
    std::uint64_t udpUnrecoveredFramesDelta = 0;  // frames given up since the previous tick
    std::uint64_t udpRecoveredDelta = 0;          // fragments repaired by FEC + NACK since the previous tick
};

struct AbrDecision {
    std::uint32_t currentBitrateKbps = 15'000;
    std::uint32_t targetBitrateKbps = 15'000;
    bool changed = false;
    AbrReason reason = AbrReason::ManualLock;
};

class AdaptiveBitrateController {
public:
    explicit AdaptiveBitrateController(const AbrConfig& cfg = {});

    void Configure(const AbrConfig& cfg);
    [[nodiscard]] AbrDecision Tick(const AbrSample& sample);
    [[nodiscard]] std::uint32_t CurrentBitrateKbps() const noexcept { return currentKbps_; }
    [[nodiscard]] std::uint32_t TargetBitrateKbps() const noexcept { return cfg_.maxBitrateKbps; }
    [[nodiscard]] AbrReason LastReason() const noexcept { return reason_; }
    [[nodiscard]] bool IsActive() const noexcept { return cfg_.enabled && !cfg_.manualLock; }

private:
    AbrConfig cfg_{};
    std::uint32_t currentKbps_ = 15'000;
    double baselineRttMs_ = 0.0;
    std::uint32_t badTicks_ = 0;
    std::uint32_t goodTicks_ = 0;
    std::uint32_t cooldownTicks_ = 0;
    std::uint32_t effectiveRecoveryHold_ = 6;
    std::uint32_t lastCongestionCeilingKbps_ = 0;
    bool recoveredSinceLastDowngrade_ = false;
    AbrReason reason_ = AbrReason::ManualLock;
};

enum class ContentionHypothesis : std::uint8_t {
    None = 0,
    ElevatedEncodeLatency = 1,
    HighGpuUtilization = 2,
    NetworkCongestion = 3,
    PossibleExternalStreamingContention = 4,  // e.g. simultaneous remote desktop + game streaming
};

[[nodiscard]] std::string_view ToString(ContentionHypothesis h) noexcept;

// Evaluates pipeline metrics and returns a hypothesis when contention symptoms are present.
// Never modifies or inspects unrelated processes.
[[nodiscard]] ContentionHypothesis AnalyzeContention(const AbrSample& sample, std::uint32_t targetFps) noexcept;

// R4.3.2: Objective stage bottleneck classifier (never uses adapter names such as Radmin vs VMware).
enum class PipelineBottleneck : std::uint8_t {
    None = 0,
    Capture = 1,
    Encoding = 2,
    Network = 3,
    Decoding = 4,
    Rendering = 5,
};

[[nodiscard]] std::string_view ToString(PipelineBottleneck b) noexcept;

struct PipelineBottleneckSample {
    std::uint32_t targetFps = 60;
    double captureFps = 0.0;
    double encodedFps = 0.0;
    double receivedFps = 0.0;
    double decodedFps = 0.0;
    double renderedFps = 0.0;
    double rttMs = 0.0;
    double jitterMs = 0.0;
    double encodeMs = 0.0;
    double decodeMs = 0.0;
    double renderMs = 0.0;
    std::size_t sendQueueDepth = 0;
    double oldestQueuedFrameAgeMs = 0.0;
    std::uint64_t droppedQueueFramesDelta = 0;
    std::uint64_t decodeErrorsDelta = 0;
};

[[nodiscard]] PipelineBottleneck ClassifyPipelineBottleneck(const PipelineBottleneckSample& s) noexcept;

// Conservative available-throughput estimate (kbps) from delivered bitrate and congestion indicators.
[[nodiscard]] std::uint32_t EstimateAvailableThroughputKbps(double deliveredKbps, std::uint32_t targetKbps,
                                                            double rttMs, double jitterMs,
                                                            std::size_t queueDepth,
                                                            std::uint64_t droppedDelta) noexcept;

}  // namespace orbit::net
