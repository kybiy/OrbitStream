#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "encoder/NvencEncoder.h"

namespace orbit::diagnostics {

struct DisplayMode {
    std::uint32_t width = 0, height = 0, refreshHz = 0;
};

struct DisplayInfo {
    std::uint32_t index = 0;  // value for the host's --display option
    std::string deviceName;   // e.g. \\.\DISPLAY1
    std::string adapterName;
    std::int32_t left = 0, top = 0;
    std::uint32_t width = 0, height = 0;
    std::uint32_t refreshHz = 0;
    std::uint32_t bitsPerPixel = 0;
    bool primary = false;
    bool hdrActive = false;
    std::vector<DisplayMode> topModes;  // highest refresh per resolution, largest first (max 8)
};

struct AdapterInfo {
    std::string name;
    std::uint32_t vendorId = 0, deviceId = 0;
    std::string vendor;
    std::uint64_t dedicatedVideoMemory = 0;
    std::string driverVersion;  // UMD version reported by DXGI
    bool software = false;
    std::vector<std::string> hwDecodeProfiles;  // DXVA/D3D11 decoder profiles reported by the driver
    std::optional<encoder::NvencProbe> nvenc;   // only probed for NVIDIA adapters
};

struct HardwareReport {
    std::string cpuName;
    std::uint32_t logicalProcessors = 0;
    std::uint64_t totalPhysicalMemory = 0;
    std::string osVersion;
    std::vector<AdapterInfo> adapters;
    std::vector<DisplayInfo> displays;
    std::vector<std::string> mfHardwareVideoEncoders;  // Media Foundation hardware encoder MFTs (all vendors)
};

[[nodiscard]] HardwareReport DetectHardware(bool probeEncoders = true);
[[nodiscard]] std::string FormatReport(const HardwareReport& report);
[[nodiscard]] std::string ToJson(const HardwareReport& report);
[[nodiscard]] std::string VendorName(std::uint32_t vendorId);

}  // namespace orbit::diagnostics
