#include "platform/HardwareInfo.h"

#include <d3d11.h>

#include <algorithm>
#include <format>
#include <set>
#include <tuple>

#include "core/Geometry.h"

namespace orbit::platform {

std::string FeatureLevelName(D3D_FEATURE_LEVEL fl) {
    switch (fl) {
        case D3D_FEATURE_LEVEL_12_1: return "12_1";
        case D3D_FEATURE_LEVEL_12_0: return "12_0";
        case D3D_FEATURE_LEVEL_11_1: return "11_1";
        case D3D_FEATURE_LEVEL_11_0: return "11_0";
        case D3D_FEATURE_LEVEL_10_1: return "10_1";
        case D3D_FEATURE_LEVEL_10_0: return "10_0";
        case D3D_FEATURE_LEVEL_9_3: return "9_3";
        default: return std::format("0x{:X}", static_cast<unsigned>(fl));
    }
}

std::string VendorName(std::uint32_t vendorId) {
    switch (vendorId) {
        case 0x10DE: return "NVIDIA";
        case 0x1002:
        case 0x1022: return "AMD";
        case 0x8086: return "Intel";
        case 0x1414: return "Microsoft";
        case 0x5143: return "Qualcomm";
        default: return vendorId ? std::format("0x{:04X}", vendorId) : "unknown";
    }
}

GpuCapabilities ProbeGpu(const D3D11Context& d3d, bool isWarp) {
    GpuCapabilities c;
    c.warp = isWarp;
    c.featureLevel = d3d.featureLevel;
    if (d3d.adapter) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(d3d.adapter->GetDesc1(&desc))) {
            c.adapterName = WideToUtf8(desc.Description);
            c.vendorId = desc.VendorId;
            c.deviceId = desc.DeviceId;
            c.dedicatedVideoMemory = desc.DedicatedVideoMemory;
            c.sharedSystemMemory = desc.SharedSystemMemory;
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) c.warp = true;
        }
        LARGE_INTEGER umd{};
        if (SUCCEEDED(d3d.adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd))) {
            const auto v = static_cast<std::uint64_t>(umd.QuadPart);
            c.driverVersion = std::format("{}.{}.{}.{}", (v >> 48) & 0xFFFF, (v >> 32) & 0xFFFF, (v >> 16) & 0xFFFF, v & 0xFFFF);
        }
    }
    if (!d3d.device) return c;
    UINT nv12 = 0;
    if (SUCCEEDED(d3d.device->CheckFormatSupport(DXGI_FORMAT_NV12, &nv12))) {
        c.nv12Texture = (nv12 & D3D11_FORMAT_SUPPORT_TEXTURE2D) != 0;
    }
    ComPtr<ID3D11VideoDevice> video;
    if (FAILED(d3d.device.As(&video))) return c;
    c.videoDevice = true;
    const UINT count = video->GetVideoDecoderProfileCount();
    for (UINT i = 0; i < count; ++i) {
        GUID g{};
        if (FAILED(video->GetVideoDecoderProfile(i, &g))) continue;
        if (g == D3D11_DECODER_PROFILE_H264_VLD_NOFGT || g == D3D11_DECODER_PROFILE_H264_VLD_FGT) {
            c.h264DecodeProfile = true;
            auto supports = [&](UINT w, UINT h) {
                D3D11_VIDEO_DECODER_DESC dd{g, w, h, DXGI_FORMAT_NV12};
                UINT configs = 0;
                return SUCCEEDED(video->GetVideoDecoderConfigCount(&dd, &configs)) && configs > 0;
            };
            c.h264Decode1080p = c.h264Decode1080p || supports(1920, 1088);
            c.h264Decode2160p = c.h264Decode2160p || supports(3840, 2160);
        }
    }
    return c;
}

ClientDisplayInfo QueryClientDisplayInfo(HWND hwnd) {
    ClientDisplayInfo info;
    HMONITOR mon = hwnd ? ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                        : ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (mon && ::GetMonitorInfoW(mon, &mi)) {
        info.deviceName = mi.szDevice;
        info.currentWidth = static_cast<std::uint32_t>(std::max<LONG>(mi.rcMonitor.right - mi.rcMonitor.left, 0));
        info.currentHeight = static_cast<std::uint32_t>(std::max<LONG>(mi.rcMonitor.bottom - mi.rcMonitor.top, 0));
    }
    info.dpi = hwnd ? ::GetDpiForWindow(hwnd) : ::GetDpiForSystem();
    if (info.dpi == 0) info.dpi = 96;

    const wchar_t* dev = info.deviceName.empty() ? nullptr : info.deviceName.c_str();
    DEVMODEW cur{};
    cur.dmSize = sizeof(cur);
    if (::EnumDisplaySettingsExW(dev, ENUM_CURRENT_SETTINGS, &cur, 0)) {
        if (cur.dmPelsWidth > 0 && cur.dmPelsHeight > 0) {
            info.currentWidth = cur.dmPelsWidth;
            info.currentHeight = cur.dmPelsHeight;
        }
        if (cur.dmDisplayFrequency > 1) info.currentRefreshHz = cur.dmDisplayFrequency;
    }

    std::set<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> seen;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    std::uint64_t bestPixels = 0;
    for (DWORD i = 0; ::EnumDisplaySettingsExW(dev, i, &dm, 0); ++i) {
        if (dm.dmBitsPerPel < 32 || dm.dmPelsWidth < 640 || dm.dmPelsHeight < 480) continue;
        const std::uint32_t hz = dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 60u;
        if (seen.emplace(dm.dmPelsWidth, dm.dmPelsHeight, hz).second) {
            info.supportedModes.push_back({dm.dmPelsWidth, dm.dmPelsHeight, hz});
        }
        const std::uint64_t px = static_cast<std::uint64_t>(dm.dmPelsWidth) * dm.dmPelsHeight;
        if (px > bestPixels || (px == bestPixels && hz > info.nativeRefreshHz)) {
            bestPixels = px;
            info.nativeWidth = dm.dmPelsWidth;
            info.nativeHeight = dm.dmPelsHeight;
            info.nativeRefreshHz = hz;
        }
    }
    if (info.nativeWidth == 0) {
        info.nativeWidth = info.currentWidth;
        info.nativeHeight = info.currentHeight;
        info.nativeRefreshHz = info.currentRefreshHz;
    }
    info.aspectRatio = AspectRatioLabel(info.currentWidth, info.currentHeight);
    return info;
}

ProfileRecommendation RecommendProfile(const GpuCapabilities& caps, std::uint32_t displayW, std::uint32_t displayH,
                                       unsigned logicalCpus, std::uint32_t displayRefreshHz) {
    ProfileRecommendation r;
    const bool hwDecode = caps.h264DecodeProfile && caps.h264Decode1080p && !caps.warp;
    const bool smallDisplay = displayW > 0 && displayH > 0 && (displayW < 1600 || displayH < 900);
    // Older Intel integrated GPUs (e.g., HD 2500 / HD 4000 on Ivy Bridge i5-3570) expose DXVA
    // H.264 1080p but lack 4K decode and have limited shared memory bandwidth.
    const bool legacyIntel = (caps.vendorId == 0x8086) && !caps.h264Decode2160p &&
                             caps.dedicatedVideoMemory <= 256ull * 1024 * 1024;
    r.legacyIntelIntegrated = legacyIntel;

    if (caps.warp || !caps.videoDevice) {
        r.profile = StreamProfile::Compatibility;
        r.width = 1280;
        r.height = 720;
        r.fps = 30;
        r.bitrateKbps = 5000;
        r.softwareDecode = true;
        r.reason = "no hardware Direct3D video device: software rendering and decoding";
        return r;
    }
    if (!hwDecode) {
        r.profile = StreamProfile::Compatibility;
        r.width = 1280;
        r.height = 720;
        r.fps = (logicalCpus >= 4) ? 30 : 30;
        r.bitrateKbps = 5000;
        r.softwareDecode = true;
        r.reason = "no DXVA H.264 decoder for 1080p: CPU decoding at 720p30";
        return r;
    }
    if (caps.featureLevel < D3D_FEATURE_LEVEL_11_0 || smallDisplay) {
        r.profile = StreamProfile::Compatibility;
        r.width = 1280;
        r.height = 720;
        r.fps = legacyIntel ? std::min<std::uint32_t>(displayRefreshHz ? displayRefreshHz : 60u, 60u) : 60u;
        r.bitrateKbps = legacyIntel ? 8000 : 10000;
        r.reason = smallDisplay ? "display smaller than 1600x900: 720p is sharper per bit"
                                : "Direct3D feature level below 11_0";
        return r;
    }
    if (legacyIntel) {
        r.profile = StreamProfile::Balanced;
        r.width = std::min<std::uint32_t>(displayW ? (displayW & ~1u) : 1920u, 1920u);
        r.height = std::min<std::uint32_t>(displayH ? (displayH & ~1u) : 1080u, 1080u);
        r.fps = std::min<std::uint32_t>(displayRefreshHz ? displayRefreshHz : 60u, 60u);
        r.bitrateKbps = 10000;
        r.reason = "older Intel integrated GPU: hardware H.264 decode capped at 1080p60 / 10 Mbps for smooth playback";
        return r;
    }
    r.profile = StreamProfile::Balanced;
    if (displayW >= 1920 && displayH >= 1080) {
        r.width = std::min<std::uint32_t>(displayW & ~1u, caps.h264Decode2160p ? 2560u : 1920u);
        r.height = std::min<std::uint32_t>(displayH & ~1u, caps.h264Decode2160p ? 1440u : 1080u);
    }
    r.fps = 60;
    r.bitrateKbps = (r.width >= 2560) ? 25000 : 15000;
    r.reason = "hardware H.264 decoding available";
    return r;
}

}  // namespace orbit::platform
