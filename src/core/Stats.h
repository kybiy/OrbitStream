#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>

#include "core/Clock.h"

namespace orbit {

// Counts events and reports a rate over the last completed ~1 s window.
class RateMeter {
public:
    void Add(std::uint64_t amount = 1) noexcept {
        std::lock_guard lock(mutex_);
        Roll();
        accum_ += amount;
        total_ += amount;
    }
    // Events (or bytes) per second over the last completed window.
    [[nodiscard]] double PerSecond() {
        std::lock_guard lock(mutex_);
        Roll();
        return lastRate_;
    }
    [[nodiscard]] std::uint64_t Total() const {
        std::lock_guard lock(mutex_);
        return total_;
    }

private:
    void Roll() noexcept {
        const auto now = NowUs();
        if (windowStart_ == 0) windowStart_ = now;
        const auto elapsed = now - windowStart_;
        if (elapsed >= 1'000'000) {
            // If more than one window has passed without events, the rate is 0.
            lastRate_ = elapsed >= 2'000'000 ? 0.0 : static_cast<double>(accum_) * 1e6 / static_cast<double>(elapsed);
            accum_ = 0;
            windowStart_ = now;
        }
    }

    mutable std::mutex mutex_;
    std::int64_t windowStart_ = 0;
    std::uint64_t accum_ = 0;
    std::uint64_t total_ = 0;
    double lastRate_ = 0.0;
};

// Average / max of a duration sample (microseconds) over the last ~1 s window.
class TimingMeter {
public:
    struct Snapshot {
        double avgMs = 0.0;
        double maxMs = 0.0;
        std::uint64_t samples = 0;
    };

    void AddUs(std::int64_t us) noexcept {
        std::lock_guard lock(mutex_);
        Roll();
        sum_ += us;
        max_ = std::max(max_, us);
        ++count_;
    }
    [[nodiscard]] Snapshot Get() {
        std::lock_guard lock(mutex_);
        Roll();
        return last_;
    }

private:
    void Roll() noexcept {
        const auto now = NowUs();
        if (windowStart_ == 0) windowStart_ = now;
        if (now - windowStart_ >= 1'000'000) {
            last_ = count_ ? Snapshot{static_cast<double>(sum_) / count_ / 1000.0, static_cast<double>(max_) / 1000.0, count_}
                           : Snapshot{};
            sum_ = 0;
            max_ = 0;
            count_ = 0;
            windowStart_ = now;
        }
    }

    std::mutex mutex_;
    std::int64_t windowStart_ = 0;
    std::int64_t sum_ = 0;
    std::int64_t max_ = 0;
    std::uint64_t count_ = 0;
    Snapshot last_{};
};

}  // namespace orbit
