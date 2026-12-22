#pragma once

// Client hardware & display capability probe (R4/R4.3): what the Diagnostics page shows,
// what resolutions/refresh rates the Client monitor supports, and what the recommended
// streaming profile is based on. Vendor-independent (Intel/AMD/NVIDIA/WARP).

#include <cstdint>
#include <string>
#include <vector>

#include "platform/D3D11.h"

namespace orbit::platform {

struct GpuCapabilities {
    std::string adapterName;
    std::uint32_t vendorId = 0, deviceId = 0;
    std::string driverVersion;          // e.g. "32.0.15.6094" (user-mode driver)
    std::uint64_t dedicatedVideoMemory = 0;
    std::uint64_t sharedSystemMemory = 0;
    D3D_FEATURE_LEVEL featureLevel{};
    bool warp = false;                  // software rasteriser (no usable GPU driver)
    bool videoDevice = false;           // ID3D11VideoDevice available (video processor)
    bool h264DecodeProfile = false;     // DXVA H.264 VLD profile exposed by the driver
    bool h264Decode1080p = false;       // decoder configuration exists for 1920x1088 NV12
    bool h264Decode2160p = false;       // ... and for 3840x2160
    bool nv12Texture = false;           // NV12 textures supported (software-decode upload path)
};

struct DisplayModeInfo {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t refreshHz = 60;

    [[nodiscard]] constexpr bool operator==(const DisplayModeInfo&) const noexcept = default;
};

struct ClientDisplayInfo {
    std::wstring deviceName;
    std::uint32_t currentWidth = 0;
    std::uint32_t currentHeight = 0;
    std::uint32_t currentRefreshHz = 60;
    std::uint32_t nativeWidth = 0;
    std::uint32_t nativeHeight = 0;
    std::uint32_t nativeRefreshHz = 60;
    std::uint32_t dpi = 96;
    std::string aspectRatio;
    std::vector<DisplayModeInfo> supportedModes;
};

[[nodiscard]] GpuCapabilities ProbeGpu(const D3D11Context& d3d, bool isWarp);
[[nodiscard]] ClientDisplayInfo QueryClientDisplayInfo(HWND hwnd);
[[nodiscard]] std::string FeatureLevelName(D3D_FEATURE_LEVEL fl);
[[nodiscard]] std::string VendorName(std::uint32_t vendorId);

enum class StreamProfile : std::uint8_t {
    Compatibility = 0,
    Balanced = 1,
    Custom = 2,
    HighQuality = 3,
    Competitive = 4,
    Automatic = 5,
};

struct ProfileRecommendation {
    StreamProfile profile = StreamProfile::Balanced;
    std::uint32_t width = 1920, height = 1080, fps = 60, bitrateKbps = 12000;
    bool softwareDecode = false;
    bool legacyIntelIntegrated = false;
    std::string reason;  // English, for logs; the UI shows a localized summary
};

// Pure function (unit tested): recommendation from capabilities and the client display size/refresh.
[[nodiscard]] ProfileRecommendation RecommendProfile(const GpuCapabilities& caps, std::uint32_t displayW,
                                                     std::uint32_t displayH, unsigned logicalCpus,
                                                     std::uint32_t displayRefreshHz = 60);

}  // namespace orbit::platform
