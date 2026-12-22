#pragma once

// R4.3 Frame pacing and rolling latency percentile calculator (p50 / p95 / p99).
// Pure logic, unit-testable without a GPU or live network.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace orbit {

struct LatencyPercentiles {
    double p50Ms = 0.0;
    double p95Ms = 0.0;
    double p99Ms = 0.0;
    double maxMs = 0.0;
    std::size_t samples = 0;
};

class LatencyWindow {
public:
    explicit LatencyWindow(std::size_t capacity = 256) : capacity_(std::max<std::size_t>(capacity, 16)) {
        samples_.reserve(capacity_);
    }

    void Add(double ms) {
        if (!std::isfinite(ms) || ms < 0.0) return;
        if (samples_.size() < capacity_) {
            samples_.push_back(ms);
        } else {
            samples_[head_] = ms;
            head_ = (head_ + 1) % capacity_;
        }
    }

    void Clear() {
        samples_.clear();
        head_ = 0;
    }

    [[nodiscard]] LatencyPercentiles Compute() const {
        LatencyPercentiles out;
        out.samples = samples_.size();
        if (samples_.empty()) return out;
        std::vector<double> sorted = samples_;
        std::sort(sorted.begin(), sorted.end());
        auto pct = [&](double p) {
            const double idx = p * static_cast<double>(sorted.size() - 1);
            const auto lo = static_cast<std::size_t>(std::floor(idx));
            const auto hi = static_cast<std::size_t>(std::ceil(idx));
            if (lo == hi) return sorted[lo];
            const double frac = idx - static_cast<double>(lo);
            return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
        };
        out.p50Ms = pct(0.50);
        out.p95Ms = pct(0.95);
        out.p99Ms = pct(0.99);
        out.maxMs = sorted.back();
        return out;
    }

private:
    std::size_t capacity_;
    std::vector<double> samples_;
    std::size_t head_ = 0;
};

enum class FramePacingMode : std::uint8_t {
    LowLatency = 0,  // Present latest decoded frame immediately (lowest latency)
    Balanced = 1,    // Smooth 1-frame pacing against display interval to reduce microstutter
};

struct PacingDecision {
    bool presentNow = true;
    std::int64_t waitUs = 0;
    bool skipStaleDecoded = false;  // Only ever skips an already-decoded display frame, never encoded P-frames
};

class FramePacer {
public:
    explicit FramePacer(std::uint32_t targetFps = 60, FramePacingMode mode = FramePacingMode::Balanced)
        : mode_(mode) {
        SetTargetFps(targetFps);
    }

    void SetTargetFps(std::uint32_t fps) noexcept {
        fps_ = std::clamp(fps, 24u, 240u);
        intervalUs_ = 1'000'000 / static_cast<std::int64_t>(fps_);
    }

    void SetMode(FramePacingMode mode) noexcept { mode_ = mode; }
    [[nodiscard]] FramePacingMode Mode() const noexcept { return mode_; }
    [[nodiscard]] std::int64_t IntervalUs() const noexcept { return intervalUs_; }

    // Evaluates whether to present the next decoded frame now, wait briefly for smooth cadence,
    // or skip a stale decoded frame because a newer decoded frame is already waiting.
    [[nodiscard]] PacingDecision Evaluate(std::int64_t nowUs, std::size_t decodedQueueDepth) const noexcept {
        PacingDecision d;
        if (decodedQueueDepth > 1) {
            d.presentNow = false;
            d.skipStaleDecoded = true;
            return d;
        }
        if (mode_ == FramePacingMode::LowLatency || lastPresentUs_ == 0) {
            d.presentNow = true;
            return d;
        }
        const std::int64_t elapsed = nowUs - lastPresentUs_;
        // Leave a 1 ms margin so we never miss a refresh window by oversleeping.
        const std::int64_t target = intervalUs_ - 1000;
        if (elapsed >= target) {
            d.presentNow = true;
            return d;
        }
        d.presentNow = false;
        d.waitUs = std::min<std::int64_t>(target - elapsed, intervalUs_);
        return d;
    }

    void OnPresented(std::int64_t nowUs) noexcept {
        if (lastPresentUs_ > 0 && nowUs > lastPresentUs_) {
            const double intervalMs = static_cast<double>(nowUs - lastPresentUs_) / 1000.0;
            intervals_.Add(intervalMs);
            const double targetMs = static_cast<double>(intervalUs_) / 1000.0;
            // Only update pacing jitter for continuous playback (ignore >500ms pauses).
            if (intervalMs <= 500.0) {
                const double devMs = std::abs(intervalMs - targetMs);
                pacingJitterMs_ += (devMs - pacingJitterMs_) / 16.0;
            }
        }
        lastPresentUs_ = nowUs;
    }

    void Reset() noexcept {
        lastPresentUs_ = 0;
        pacingJitterMs_ = 0.0;
        intervals_.Clear();
    }

    [[nodiscard]] LatencyPercentiles FrameIntervalPercentiles() const { return intervals_.Compute(); }
    [[nodiscard]] double PacingJitterMs() const noexcept { return pacingJitterMs_; }

private:
    std::uint32_t fps_ = 60;
    std::int64_t intervalUs_ = 16'666;
    FramePacingMode mode_ = FramePacingMode::Balanced;
    std::int64_t lastPresentUs_ = 0;
    double pacingJitterMs_ = 0.0;
    LatencyWindow intervals_{180};
};

}  // namespace orbit
