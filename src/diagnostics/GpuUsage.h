#pragma once

#include <memory>

namespace orbit::diagnostics {

struct GpuEngineUsage {
    bool available = false;
    double graphics3D = 0;   // %
    double videoEncode = 0;  // %
    double videoDecode = 0;  // %
    double copy = 0;         // %
};

// Samples the Windows "GPU Engine" performance counters (the same source Task
// Manager uses), summed system-wide per engine type. Values are approximate:
// they are utilisation of an engine's time, not a hardware-level measurement.
class GpuUsageSampler {
public:
    GpuUsageSampler();
    ~GpuUsageSampler();
    GpuUsageSampler(const GpuUsageSampler&) = delete;
    GpuUsageSampler& operator=(const GpuUsageSampler&) = delete;

    // Call periodically (>= ~500 ms apart). The first call primes the counters.
    [[nodiscard]] GpuEngineUsage Sample();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace orbit::diagnostics
