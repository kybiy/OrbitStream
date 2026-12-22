#pragma once

#include <cstdint>
#include <mutex>

namespace orbit::security {

// Limits authentication attempts: after `maxFailures` consecutive failures,
// all attempts are refused for `lockoutUs`. Time is injected for testability.
class AuthGuard {
public:
    AuthGuard(std::uint32_t maxFailures, std::int64_t lockoutUs) : maxFailures_(maxFailures), lockoutUs_(lockoutUs) {}

    // True if an attempt may be evaluated now.
    [[nodiscard]] bool MayAttempt(std::int64_t nowUs) {
        std::lock_guard lock(mutex_);
        if (lockedUntilUs_ != 0 && nowUs >= lockedUntilUs_) {
            lockedUntilUs_ = 0;
            failures_ = 0;
        }
        return lockedUntilUs_ == 0;
    }
    void RecordFailure(std::int64_t nowUs) {
        std::lock_guard lock(mutex_);
        if (++failures_ >= maxFailures_) lockedUntilUs_ = nowUs + lockoutUs_;
    }
    void RecordSuccess() {
        std::lock_guard lock(mutex_);
        failures_ = 0;
    }
    [[nodiscard]] std::uint32_t Failures() const {
        std::lock_guard lock(mutex_);
        return failures_;
    }

private:
    const std::uint32_t maxFailures_;
    const std::int64_t lockoutUs_;
    mutable std::mutex mutex_;
    std::uint32_t failures_ = 0;
    std::int64_t lockedUntilUs_ = 0;
};

}  // namespace orbit::security
