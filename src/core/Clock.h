#pragma once

#include <chrono>
#include <cstdint>

namespace orbit {

// Monotonic microsecond timestamps (QueryPerformanceCounter-backed on MSVC).
// Valid for comparing events inside one process / one machine only.
using Clock = std::chrono::steady_clock;
using Micros = std::chrono::microseconds;

[[nodiscard]] inline std::int64_t NowUs() noexcept {
    return std::chrono::duration_cast<Micros>(Clock::now().time_since_epoch()).count();
}

// Measures an interval in microseconds.
class StopWatch {
public:
    StopWatch() noexcept : start_(Clock::now()) {}
    void Reset() noexcept { start_ = Clock::now(); }
    [[nodiscard]] std::int64_t ElapsedUs() const noexcept {
        return std::chrono::duration_cast<Micros>(Clock::now() - start_).count();
    }

private:
    Clock::time_point start_;
};

}  // namespace orbit
