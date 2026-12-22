#pragma once

// R5.4 UDP media recovery building blocks. Pure, deterministic, unit-testable: no sockets, no threads,
// no clocks (every call takes nowUs).
//
// Stage 1 (freeze fix):
//   KeyframeRequestPolicy  - an IDR request is never lost: a loss inside the cooldown is deferred, and while
//                            no keyframe has been delivered the request is retried (R5.3 asked only once and
//                            the Host runs an infinite GOP, so one lost IDR froze video forever).
//   VideoLivenessWatchdog  - detects "media flows but video makes no progress" (ping/audio alive, 0 fps).
//   ComputePaceSchedule    - spreads the fragments of a large frame over a bounded sub-frame budget.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace orbit::net::udp {

// ---- IDR request policy (client) ----------------------------------------------------------------
class KeyframeRequestPolicy {
public:
    struct Config {
        std::int64_t cooldownUs = 300'000;    // minimum spacing between two requests
        std::int64_t minRetryUs = 600'000;    // re-request while still waiting for a keyframe
        std::int64_t maxRetryUs = 1'500'000;
    };
    KeyframeRequestPolicy() = default;
    explicit KeyframeRequestPolicy(Config cfg) : cfg_(cfg) {}

    // Start waiting for the first keyframe (UDP just became active). No request is sent before the retry
    // interval, because the Host sends an IDR on activation by itself.
    void Arm(std::int64_t nowUs) noexcept {
        awaiting_ = true;
        pending_ = false;
        lastRequestUs_ = nowUs;
    }
    // A frame was lost / a broken chain was dropped: a keyframe is needed.
    void OnLoss() noexcept {
        pending_ = true;
        awaiting_ = true;
    }
    void OnKeyframeDelivered() noexcept {
        pending_ = false;
        awaiting_ = false;
    }
    void SetRttUs(std::int64_t rttUs) noexcept { rttUs_ = std::max<std::int64_t>(0, rttUs); }

    // True when a KeyframeRequest must be sent now.
    [[nodiscard]] bool Poll(std::int64_t nowUs) noexcept {
        const std::int64_t since = nowUs - lastRequestUs_;
        bool fire = false;
        if (pending_ && (lastRequestUs_ == kNever || since >= cfg_.cooldownUs)) fire = true;
        else if (awaiting_ && lastRequestUs_ != kNever && since >= RetryUs()) fire = true;
        if (!fire) return false;
        pending_ = false;
        lastRequestUs_ = nowUs;
        ++requests_;
        return true;
    }
    [[nodiscard]] bool Awaiting() const noexcept { return awaiting_; }
    [[nodiscard]] std::uint64_t Requests() const noexcept { return requests_; }
    [[nodiscard]] std::int64_t RetryUs() const noexcept {
        return std::clamp<std::int64_t>(3 * rttUs_ + 200'000, cfg_.minRetryUs, cfg_.maxRetryUs);
    }

private:
    static constexpr std::int64_t kNever = INT64_MIN;
    Config cfg_{};
    bool pending_ = false;
    bool awaiting_ = false;
    std::int64_t lastRequestUs_ = kNever;
    std::int64_t rttUs_ = 0;
    std::uint64_t requests_ = 0;
};

// ---- video liveness watchdog (client and host) ---------------------------------------------------
// "Expected" events prove the Host is producing video (client: video fragments arriving; host: frames
// sent over UDP). "Progress" events prove video reaches the decoder (client: a complete frame delivered;
// host: ClientStats reporting received fps > 0). Stalled = enough expected events, no progress for the
// whole window, and the Host is still sending right now. A static scene sends nothing, so it never trips.
class VideoLivenessWatchdog {
public:
    struct Config {
        std::int64_t windowUs = 3'000'000;
        std::uint64_t minExpected = 20;
        std::int64_t recentExpectedUs = 1'000'000;
    };
    VideoLivenessWatchdog() = default;
    explicit VideoLivenessWatchdog(Config cfg) : cfg_(cfg) {}

    void Arm(std::int64_t nowUs) noexcept {
        armed_ = true;
        lastProgressUs_ = nowUs;
        hasActive_ = false;
        activeSinceUs_ = 0;
        expected_ = 0;
        lastExpectedUs_ = INT64_MIN / 2;
    }
    void Disarm() noexcept {
        armed_ = false;
        hasActive_ = false;
        activeSinceUs_ = 0;
    }
    void OnExpected(std::int64_t nowUs, std::uint64_t n = 1) noexcept {
        if (n == 0) return;
        // R5.4.2: anchor continuous activity whenever video starts or resumes after a quiet gap
        // (game launch, loading screen, static menu, or viewport switch) so elapsed idle time
        // never triggers a false-positive video-stalled fallback.
        if (!hasActive_ || expected_ == 0 || (nowUs - lastExpectedUs_) > cfg_.recentExpectedUs) {
            hasActive_ = true;
            activeSinceUs_ = nowUs;
            expected_ = 0;
        }
        expected_ += n;
        lastExpectedUs_ = nowUs;
    }
    void OnProgress(std::int64_t nowUs) noexcept {
        lastProgressUs_ = nowUs;
        hasActive_ = false;
        activeSinceUs_ = 0;
        expected_ = 0;
    }
    [[nodiscard]] bool Stalled(std::int64_t nowUs) const noexcept {
        return armed_ && hasActive_ && expected_ >= cfg_.minExpected &&
               nowUs - activeSinceUs_ >= cfg_.windowUs &&
               nowUs - lastProgressUs_ >= cfg_.windowUs &&
               nowUs - lastExpectedUs_ <= cfg_.recentExpectedUs;
    }
    [[nodiscard]] std::uint64_t ExpectedSinceProgress() const noexcept { return expected_; }
    [[nodiscard]] std::int64_t MsSinceProgress(std::int64_t nowUs) const noexcept {
        const std::int64_t ref = hasActive_ ? std::max(lastProgressUs_, activeSinceUs_) : lastProgressUs_;
        return (nowUs - ref) / 1000;
    }

private:
    Config cfg_{};
    bool armed_ = false;
    bool hasActive_ = false;
    std::int64_t lastProgressUs_ = 0;
    std::int64_t activeSinceUs_ = 0;
    std::uint64_t expected_ = 0;
    std::int64_t lastExpectedUs_ = INT64_MIN / 2;
};

// ---- fragment micro-pacing (host) ------------------------------------------------------------------
// R5.3 wrote every fragment of a frame back-to-back (an IDR of ~130-400 datagrams in well under 1 ms).
// Bursts like that overflow shallow queues (VPN TUN rings, Wi-Fi/ISP buffers) and the tail of the IDR is
// dropped even when the average bitrate is low. The schedule sends a small head burst immediately and
// spreads the rest at paceRate, never longer than the sub-frame budget, so latency stays bounded.
struct PaceConfig {
    std::uint32_t bitrateKbps = 10'000;
    std::uint32_t fps = 60;
    std::size_t headBurst = 8;                 // datagrams sent immediately (~9 KB)
    double rateMultiplier = 4.0;               // pace at >= 4x the encoder bitrate ...
    std::uint32_t minPaceKbps = 40'000;        // ... and never slower than 40 Mbit/s
    double pFrameBudgetFraction = 0.45;        // R8.1: P-frames <= 0.45 frame interval (7.5 ms at 60 fps, 3.75 at 120)
    double keyFrameBudgetFraction = 1.0;       // R8.1: IDR <= 1 frame interval (16 ms cap at 60 fps as before, 8.3 at 120)
    std::int64_t maxSpreadUs = 16'000;         // absolute cap
};

// Offsets (us, relative to the first datagram) for `count` datagrams of `bytesEach` (average) bytes.
[[nodiscard]] inline std::vector<std::int64_t> ComputePaceSchedule(std::size_t count, std::size_t bytesEach, bool keyframe,
                                                                   const PaceConfig& c) {
    std::vector<std::int64_t> at(count, 0);
    if (count <= c.headBurst || count == 0) return at;
    const double paceKbps = std::max<double>(c.minPaceKbps, c.bitrateKbps * c.rateMultiplier);
    const double usPerDatagram = static_cast<double>(bytesEach) * 8.0 * 1000.0 / paceKbps;  // bits / (kbit/ms) -> us
    const double frameUs = 1'000'000.0 / std::max<std::uint32_t>(c.fps, 1);
    const double budget = std::min<double>(static_cast<double>(c.maxSpreadUs),
                                           frameUs * (keyframe ? c.keyFrameBudgetFraction : c.pFrameBudgetFraction));
    const std::size_t paced = count - c.headBurst;
    const double step = std::min(usPerDatagram, budget / static_cast<double>(paced));
    for (std::size_t i = c.headBurst; i < count; ++i) {
        at[i] = static_cast<std::int64_t>(step * static_cast<double>(i - c.headBurst + 1));
    }
    return at;
}

}  // namespace orbit::net::udp
