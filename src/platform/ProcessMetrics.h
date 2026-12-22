#pragma once

#include <cstdint>

namespace orbit::platform {

struct ProcessSample {
    double cpuPercent = 0.0;  // of all logical processors (100% = whole machine busy)
    std::uint64_t workingSetBytes = 0;
    std::uint64_t privateBytes = 0;
    std::uint64_t peakWorkingSetBytes = 0;
    std::uint32_t handleCount = 0;
};

// Samples CPU usage (delta since previous Sample()) and memory for this process.
class ProcessMetrics {
public:
    ProcessMetrics();
    [[nodiscard]] ProcessSample Sample();

private:
    std::uint64_t lastWallUs_ = 0;
    std::uint64_t lastCpu100ns_ = 0;
    unsigned processors_ = 1;
};

}  // namespace orbit::platform
