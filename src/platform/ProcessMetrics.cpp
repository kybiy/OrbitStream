#include "platform/ProcessMetrics.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>

#include "core/Clock.h"

namespace orbit::platform {
namespace {

std::uint64_t ProcessCpu100ns() {
    FILETIME create{}, exit{}, kernel{}, user{};
    if (!::GetProcessTimes(::GetCurrentProcess(), &create, &exit, &kernel, &user)) return 0;
    auto toU64 = [](FILETIME ft) { return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; };
    return toU64(kernel) + toU64(user);
}

}  // namespace

ProcessMetrics::ProcessMetrics()
    : lastWallUs_(static_cast<std::uint64_t>(NowUs())),
      lastCpu100ns_(ProcessCpu100ns()),
      processors_(std::max(1u, static_cast<unsigned>(::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)))) {}

ProcessSample ProcessMetrics::Sample() {
    ProcessSample s;
    const auto wall = static_cast<std::uint64_t>(NowUs());
    const auto cpu = ProcessCpu100ns();
    const auto wallDelta = wall - lastWallUs_;
    if (wallDelta > 0) {
        const double cpuUs = static_cast<double>(cpu - lastCpu100ns_) / 10.0;
        s.cpuPercent = cpuUs * 100.0 / (static_cast<double>(wallDelta) * processors_);
    }
    lastWallUs_ = wall;
    lastCpu100ns_ = cpu;

    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (::GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        s.workingSetBytes = pmc.WorkingSetSize;
        s.privateBytes = pmc.PrivateUsage;
        s.peakWorkingSetBytes = pmc.PeakWorkingSetSize;
    }
    DWORD handles = 0;
    if (::GetProcessHandleCount(::GetCurrentProcess(), &handles)) s.handleCount = handles;
    return s;
}

}  // namespace orbit::platform
