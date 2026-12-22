#include "network/AdaptiveBitrate.h"

#include <algorithm>
#include <cmath>

namespace orbit::net {

std::string_view ToString(AbrReason r) noexcept {
    switch (r) {
        case AbrReason::ManualLock: return "manual-lock";
        case AbrReason::ConservativeStartup: return "conservative-startup";
        case AbrReason::Stable: return "stable";
        case AbrReason::QueueBackpressure: return "queue-backpressure";
        case AbrReason::NetworkCongestion: return "network-congestion";
        case AbrReason::GradualRecovery: return "gradual-recovery";
        case AbrReason::UdpLoss: return "udp-loss";
    }
    return "unknown";
}

std::string_view ToString(ContentionHypothesis h) noexcept {
    switch (h) {
        case ContentionHypothesis::None: return "none";
        case ContentionHypothesis::ElevatedEncodeLatency: return "elevated-encode-latency";
        case ContentionHypothesis::HighGpuUtilization: return "high-gpu-utilization";
        case ContentionHypothesis::NetworkCongestion: return "network-congestion";
        case ContentionHypothesis::PossibleExternalStreamingContention: return "possible-external-streaming-contention";
    }
    return "none";
}

AbrConfig MakeAbrConfig(bool adaptive, std::uint32_t maxKbps, std::uint32_t width, std::uint32_t height, std::uint32_t fps) noexcept {
    AbrConfig c;
    c.enabled = adaptive;
    c.manualLock = !adaptive;
    c.maxBitrateKbps = maxKbps;
    c.targetFps = fps;
    std::uint32_t floor = 2500;
    if (fps >= 90) {
        const double pixelRate = static_cast<double>(width) * height * fps / (1920.0 * 1080.0 * 120.0);
        floor = static_cast<std::uint32_t>(std::clamp(8000.0 * pixelRate, 2500.0, 10'000.0));
        floor = std::min(floor, std::max<std::uint32_t>(2500u, maxKbps * 6 / 10));
    }
    c.minBitrateKbps = std::min(floor, maxKbps);
    return c;
}

AdaptiveBitrateController::AdaptiveBitrateController(const AbrConfig& cfg) { Configure(cfg); }

void AdaptiveBitrateController::Configure(const AbrConfig& cfg) {
    cfg_ = cfg;
    cfg_.minBitrateKbps = std::clamp(cfg_.minBitrateKbps, 500u, 150'000u);
    cfg_.maxBitrateKbps = std::clamp(cfg_.maxBitrateKbps, cfg_.minBitrateKbps, 150'000u);
    cfg_.startupFraction = std::clamp(cfg_.startupFraction, 0.35, 1.0);
    cfg_.downgradeConfirmTicks = std::max<std::uint32_t>(cfg_.downgradeConfirmTicks, 1u);
    cfg_.recoveryHoldTicks = std::max<std::uint32_t>(cfg_.recoveryHoldTicks, 2u);
    cfg_.maxRecoveryHoldTicks = std::max<std::uint32_t>(cfg_.maxRecoveryHoldTicks, cfg_.recoveryHoldTicks);

    baselineRttMs_ = 0.0;
    badTicks_ = 0;
    goodTicks_ = 0;
    cooldownTicks_ = 0;
    effectiveRecoveryHold_ = cfg_.recoveryHoldTicks;
    lastCongestionCeilingKbps_ = 0;
    recoveredSinceLastDowngrade_ = false;

    if (!cfg_.enabled || cfg_.manualLock) {
        currentKbps_ = cfg_.maxBitrateKbps;
        reason_ = AbrReason::ManualLock;
    } else {
        const auto start = static_cast<std::uint32_t>(std::lround(cfg_.maxBitrateKbps * cfg_.startupFraction));
        currentKbps_ = std::clamp(start, cfg_.minBitrateKbps, cfg_.maxBitrateKbps);
        reason_ = AbrReason::ConservativeStartup;
    }
}

AbrDecision AdaptiveBitrateController::Tick(const AbrSample& sample) {
    AbrDecision out;
    out.targetBitrateKbps = cfg_.maxBitrateKbps;

    if (!cfg_.enabled || cfg_.manualLock) {
        out.currentBitrateKbps = cfg_.maxBitrateKbps;
        out.changed = (currentKbps_ != cfg_.maxBitrateKbps);
        currentKbps_ = cfg_.maxBitrateKbps;
        reason_ = AbrReason::ManualLock;
        out.reason = reason_;
        return out;
    }

    // Evaluate congestion before letting baselineRttMs_ drift upward, so sustained
    // bufferbloat cannot silently raise the baseline and mask queueing delay.
    if (sample.rttMs > 0.0 && (baselineRttMs_ <= 0.0 || sample.rttMs < baselineRttMs_)) {
        baselineRttMs_ = baselineRttMs_ <= 0.0 ? sample.rttMs : (baselineRttMs_ * 0.7 + sample.rttMs * 0.3);
    }

    const std::size_t deepQueue = cfg_.targetFps >= 90 ? 4 : 2;  // ~33 ms of queued video either way
    const bool backpressure = (sample.droppedQueueFullDelta > 0) || (sample.sendQueueDepth >= deepQueue) ||
                              (sample.sendLatencyMs > 18.0) || (sample.oldestQueuedFrameAgeMs > 45.0);
    const bool rttSpike = (baselineRttMs_ > 0.0 && sample.rttMs > std::max(45.0, baselineRttMs_ * 1.65)) ||
                          (sample.jitterMs > 25.0);

    // R5.4: on UDP, loss that FEC + NACK could not repair (or raw loss beyond the ~3 % FEC design point) is
    // a congestion signal; repaired loss is not (random Wi-Fi/VPN loss must not drag the bitrate down).
    const bool udpLoss = sample.udpActive && (sample.udpUnrecoveredFramesDelta >= 2 || sample.udpLossPct >= 5.0);
    const bool udpSevere = sample.udpActive && sample.udpUnrecoveredFramesDelta >= 6;

    if (backpressure || rttSpike || udpLoss) {
        goodTicks_ = 0;
        if (cooldownTicks_ > 0) {
            --cooldownTicks_;
            out.currentBitrateKbps = currentKbps_;
            out.reason = reason_;
            return out;
        }
        ++badTicks_;
        // Immediate step-down on actual frame drops; otherwise require hysteresis confirmation.
        if (sample.droppedQueueFullDelta > 0 || udpSevere || badTicks_ >= cfg_.downgradeConfirmTicks) {
            badTicks_ = 0;
            // If we just probed upward and hit congestion again, back off recovery hold
            // exponentially (up to maxRecoveryHoldTicks) to eliminate sawtooth oscillation.
            if (recoveredSinceLastDowngrade_) {
                effectiveRecoveryHold_ = std::min(cfg_.maxRecoveryHoldTicks, effectiveRecoveryHold_ * 2u);
            } else {
                effectiveRecoveryHold_ = cfg_.recoveryHoldTicks;
            }
            lastCongestionCeilingKbps_ = currentKbps_;
            recoveredSinceLastDowngrade_ = false;
            cooldownTicks_ = cfg_.postDowngradeCooldownTicks;

            const auto next = std::max(cfg_.minBitrateKbps,
                                       static_cast<std::uint32_t>(std::lround(currentKbps_ * 0.80)));
            out.changed = (next != currentKbps_);
            currentKbps_ = next;
            reason_ = backpressure ? AbrReason::QueueBackpressure : (rttSpike ? AbrReason::NetworkCongestion : AbrReason::UdpLoss);
            out.currentBitrateKbps = currentKbps_;
            out.reason = reason_;
            return out;
        }
        out.currentBitrateKbps = currentKbps_;
        out.reason = reason_;
        return out;
    }

    // Healthy tick: allow very slow upward baseline tracking, decay cooldown, and
    // count toward gradual recovery.
    if (sample.rttMs > 0.0 && baselineRttMs_ > 0.0 && sample.rttMs > baselineRttMs_) {
        baselineRttMs_ = baselineRttMs_ * 0.98 + sample.rttMs * 0.02;
    }
    if (cooldownTicks_ > 0) --cooldownTicks_;
    badTicks_ = 0;
    ++goodTicks_;
    if (currentKbps_ < cfg_.maxBitrateKbps && goodTicks_ >= effectiveRecoveryHold_) {
        goodTicks_ = 0;
        // Use a gentler 5% probe step when approaching a previously observed congestion ceiling.
        const bool nearCeiling = lastCongestionCeilingKbps_ > 0 && currentKbps_ * 10u >= lastCongestionCeilingKbps_ * 8u;
        const double stepFrac = nearCeiling ? 0.05 : 0.10;
        const std::uint32_t step =
            std::max<std::uint32_t>(cfg_.targetFps >= 90 ? 500u : 250u, static_cast<std::uint32_t>(std::lround(currentKbps_ * stepFrac)));
        const auto next = std::min(cfg_.maxBitrateKbps, currentKbps_ + step);
        out.changed = (next != currentKbps_);
        currentKbps_ = next;
        recoveredSinceLastDowngrade_ = true;
        if (lastCongestionCeilingKbps_ > 0 && currentKbps_ > lastCongestionCeilingKbps_) {
            // Link capacity improved past the old ceiling; relax hold back to nominal.
            effectiveRecoveryHold_ = cfg_.recoveryHoldTicks;
            lastCongestionCeilingKbps_ = 0;
        }
        reason_ = (currentKbps_ == cfg_.maxBitrateKbps) ? AbrReason::Stable : AbrReason::GradualRecovery;
    } else if (currentKbps_ == cfg_.maxBitrateKbps) {
        reason_ = AbrReason::Stable;
    }

    out.currentBitrateKbps = currentKbps_;
    out.reason = reason_;
    return out;
}

ContentionHypothesis AnalyzeContention(const AbrSample& sample, std::uint32_t targetFps) noexcept {
    const double frameBudgetMs = targetFps > 0 ? (1000.0 / static_cast<double>(targetFps)) : 16.67;
    const bool highEncode = sample.encodeLatencyMs > std::max(8.0, frameBudgetMs * 0.65);
    const bool highGpu = sample.gpuUtilPercent >= 92.0;
    const bool netCongested = sample.droppedQueueFullDelta > 0 || sample.sendLatencyMs > 20.0 || sample.jitterMs > 25.0;

    // Simultaneous encode/GPU pressure + network saturation is the signature seen when
    // another remote-desktop or screen-capture tool streams alongside OrbitStream.
    if ((highEncode || highGpu) && netCongested) {
        return ContentionHypothesis::PossibleExternalStreamingContention;
    }
    if (highEncode) return ContentionHypothesis::ElevatedEncodeLatency;
    if (highGpu) return ContentionHypothesis::HighGpuUtilization;
    if (netCongested) return ContentionHypothesis::NetworkCongestion;
    return ContentionHypothesis::None;
}

std::string_view ToString(PipelineBottleneck b) noexcept {
    switch (b) {
        case PipelineBottleneck::None: return "none";
        case PipelineBottleneck::Capture: return "capture";
        case PipelineBottleneck::Encoding: return "encoding";
        case PipelineBottleneck::Network: return "network";
        case PipelineBottleneck::Decoding: return "decoding";
        case PipelineBottleneck::Rendering: return "rendering";
    }
    return "none";
}

PipelineBottleneck ClassifyPipelineBottleneck(const PipelineBottleneckSample& s) noexcept {
    const double fps = s.targetFps > 0 ? static_cast<double>(s.targetFps) : 60.0;
    const double budgetMs = 1000.0 / fps;

    // 1. Network: queue drops, stale send queue buildup, high jitter or severe RTT + FPS loss in transit.
    const bool highFps = fps >= 90.0;  // R8.1: an 8.3 / 11.1 ms budget needs tighter stage limits than the 10 ms floor
    const double stageMs = highFps ? budgetMs * 0.72 : std::max(10.0, budgetMs * 0.75);  // 6 ms at 120 fps
    if (s.droppedQueueFramesDelta > 0 || s.sendQueueDepth >= (highFps ? 4u : 2u) || s.oldestQueuedFrameAgeMs > std::max(35.0, budgetMs * 2.0) ||
        (s.jitterMs > 25.0 && s.rttMs > 60.0) ||
        (s.encodedFps >= fps * 0.80 && s.receivedFps > 0.0 && s.receivedFps < s.encodedFps * 0.80)) {
        return PipelineBottleneck::Network;
    }
    // 2. Encoding: NVENC latency exceeds 75% of frame budget or encoded FPS lags capture FPS.
    if (s.encodeMs > stageMs ||
        (s.captureFps >= fps * 0.80 && s.encodedFps > 0.0 && s.encodedFps < s.captureFps * 0.80)) {
        return PipelineBottleneck::Encoding;
    }
    // 3. Decoding: decode latency exceeds 75% of frame budget, decode errors, or decoded FPS lags received FPS.
    if (s.decodeErrorsDelta > 0 || s.decodeMs > stageMs ||
        (s.receivedFps >= fps * 0.80 && s.decodedFps > 0.0 && s.decodedFps < s.receivedFps * 0.80)) {
        return PipelineBottleneck::Decoding;
    }
    // 4. Rendering: blit+present latency exceeds frame budget or rendered FPS lags decoded FPS.
    if (s.renderMs > (highFps ? budgetMs * 0.90 : std::max(12.0, budgetMs * 0.90)) ||
        (s.decodedFps >= fps * 0.80 && s.renderedFps > 0.0 && s.renderedFps < s.decodedFps * 0.80)) {
        return PipelineBottleneck::Rendering;
    }
    // 5. Capture: capture FPS itself is well below target while downstream stages are fast and unblocked.
    if (s.captureFps > 0.0 && s.captureFps < fps * 0.65 && s.encodeMs < budgetMs * 0.50) {
        return PipelineBottleneck::Capture;
    }
    return PipelineBottleneck::None;
}

std::uint32_t EstimateAvailableThroughputKbps(double deliveredKbps, std::uint32_t targetKbps, double rttMs,
                                              double jitterMs, std::size_t queueDepth,
                                              std::uint64_t droppedDelta) noexcept {
    const double base = deliveredKbps > 100.0 ? deliveredKbps : static_cast<double>(targetKbps);
    if (droppedDelta > 0 || queueDepth >= 2) {
        return static_cast<std::uint32_t>(std::clamp(std::lround(base * 0.85), 500l, 500'000l));
    }
    if (jitterMs > 25.0 || rttMs > 120.0) {
        return static_cast<std::uint32_t>(std::clamp(std::lround(base * 0.95), 500l, 500'000l));
    }
    // Uncongested link: at least what we are delivering cleanly (or target if uncapped).
    const double headroom = std::max(base * 1.15, static_cast<double>(targetKbps));
    return static_cast<std::uint32_t>(std::clamp(std::lround(headroom), 500l, 500'000l));
}

}  // namespace orbit::net
