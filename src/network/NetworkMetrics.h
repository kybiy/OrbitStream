#pragma once

// R5.1 Real network jitter estimators separated from application queue latency
// and frame pacing. Pure logic, clock-offset invariant where applicable, and
// unit-testable without live sockets.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace orbit::net {

// RFC 3550-style smoothed RTT variation estimator.
// Must be updated strictly when a new Pong arrives (never from UI polling),
// so identical consecutive RTTs decay jitter cleanly toward zero.
class RttJitterEstimator {
public:
    explicit RttJitterEstimator(double gain = 0.125) noexcept : gain_(std::clamp(gain, 0.01, 0.5)) {}

    void AddRttUs(std::int64_t rttUs) noexcept {
        if (rttUs <= 0) return;
        const double rttMs = static_cast<double>(rttUs) / 1000.0;
        if (!std::isfinite(rttMs)) return;
        if (samples_ == 0) {
            minRttMs_ = rttMs;
            lastRttMs_ = rttMs;
            jitterMs_ = 0.0;
            samples_ = 1;
            return;
        }
        const double diff = std::abs(rttMs - lastRttMs_);
        jitterMs_ += (diff - jitterMs_) * gain_;
        if (rttMs < minRttMs_) minRttMs_ = rttMs;
        lastRttMs_ = rttMs;
        ++samples_;
    }

    void Reset() noexcept {
        samples_ = 0;
        lastRttMs_ = 0.0;
        minRttMs_ = 0.0;
        jitterMs_ = 0.0;
    }

    [[nodiscard]] double LastRttMs() const noexcept { return lastRttMs_; }
    [[nodiscard]] double MinRttMs() const noexcept { return minRttMs_; }
    [[nodiscard]] double JitterMs() const noexcept { return jitterMs_; }
    [[nodiscard]] std::uint64_t Samples() const noexcept { return samples_; }

private:
    double gain_ = 0.125;
    std::uint64_t samples_ = 0;
    double lastRttMs_ = 0.0;
    double minRttMs_ = 0.0;
    double jitterMs_ = 0.0;
};

// RFC 3550 inter-arrival transit jitter for media packets:
//   D(i) = (recvUs_i - recvUs_{i-1}) - (sendUs_i - sendUs_{i-1})
//   J(i) = J(i-1) + (|D(i)| - J(i-1)) / 16
// Any constant clock offset between Host and Client cancels out in D(i).
// Idle gaps / pauses (send delta <= 0 or > maxGapUs) re-anchor without
// polluting network jitter with application pauses or static scenes.
class TransitJitterEstimator {
public:
    explicit TransitJitterEstimator(std::int64_t maxGapUs = 500'000) noexcept
        : maxGapUs_(std::max<std::int64_t>(maxGapUs, 50'000)) {}

    void AddPacket(std::int64_t sendUs, std::int64_t recvUs) noexcept {
        if (sendUs <= 0 || recvUs <= 0) return;
        if (!hasPrev_) {
            prevSendUs_ = sendUs;
            prevRecvUs_ = recvUs;
            hasPrev_ = true;
            return;
        }
        const std::int64_t dSend = sendUs - prevSendUs_;
        const std::int64_t dRecv = recvUs - prevRecvUs_;
        prevSendUs_ = sendUs;
        prevRecvUs_ = recvUs;
        // Re-anchor across pauses, static-scene idle gaps, or clock resets.
        if (dSend <= 0 || dSend > maxGapUs_ || dRecv < 0 || dRecv > maxGapUs_ * 2) {
            return;
        }
        const double transitDeltaMs = std::abs(static_cast<double>(dRecv - dSend)) / 1000.0;
        if (!std::isfinite(transitDeltaMs)) return;
        jitterMs_ += (transitDeltaMs - jitterMs_) / 16.0;
        ++samples_;
    }

    void Reset() noexcept {
        hasPrev_ = false;
        prevSendUs_ = 0;
        prevRecvUs_ = 0;
        jitterMs_ = 0.0;
        samples_ = 0;
    }

    [[nodiscard]] double JitterMs() const noexcept { return jitterMs_; }
    [[nodiscard]] std::uint64_t Samples() const noexcept { return samples_; }

private:
    std::int64_t maxGapUs_ = 500'000;
    bool hasPrev_ = false;
    std::int64_t prevSendUs_ = 0;
    std::int64_t prevRecvUs_ = 0;
    double jitterMs_ = 0.0;
    std::uint64_t samples_ = 0;
};

}  // namespace orbit::net
