#include "diagnostics/HardwareInfo.h"

#include <windows.h>
#include <intrin.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>

#include <algorithm>
#include <format>
#include <cstring>
#include <map>
#include <sstream>

#include "core/Json.h"
#include "platform/D3D11.h"

namespace orbit::diagnostics {
namespace {

using platform::ComPtr;
using platform::WideToUtf8;

std::string CpuBrand() {
    int regs[4]{};
    __cpuid(regs, 0x80000000);
    if (static_cast<unsigned>(regs[0]) < 0x80000004) return "<unknown CPU>";
    char brand[49]{};
    for (int i = 0; i < 3; ++i) {
        __cpuid(regs, 0x80000002 + i);
        std::memcpy(brand + i * 16, regs, 16);
    }
    std::string s(brand);
    s.erase(s.find_last_not_of(' ') + 1);
    s.erase(0, s.find_first_not_of(' '));
    return s;
}

std::string OsVersion() {
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    auto fn = reinterpret_cast<RtlGetVersionFn>(::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    RTL_OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof(v);
    if (!fn || fn(&v) != 0) return "Windows (unknown version)";
    return std::format("Windows {}.{} build {}", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
}

struct ProfileName {
    GUID guid;
    const char* name;
};

const ProfileName kDecodeProfiles[] = {
    {D3D11_DECODER_PROFILE_H264_VLD_NOFGT, "H.264 (VLD, no FGT)"},
    {D3D11_DECODER_PROFILE_HEVC_VLD_MAIN, "HEVC Main"},
    {D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10, "HEVC Main10"},
    {D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0, "VP9 Profile 0"},
    {D3D11_DECODER_PROFILE_VP9_VLD_10BIT_PROFILE2, "VP9 Profile 2 (10-bit)"},
    {D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0, "AV1 Main (Profile 0)"},
    {D3D11_DECODER_PROFILE_MPEG2_VLD, "MPEG-2"},
    {D3D11_DECODER_PROFILE_VC1_D2010, "VC-1"},
};

std::vector<std::string> DecodeProfiles(ID3D11Device* device) {
    std::vector<std::string> result;
    ComPtr<ID3D11VideoDevice> vd;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&vd)))) return result;
    const UINT count = vd->GetVideoDecoderProfileCount();
    for (UINT i = 0; i < count; ++i) {
        GUID g{};
        if (FAILED(vd->GetVideoDecoderProfile(i, &g))) continue;
        for (const auto& p : kDecodeProfiles) {
            if (p.guid == g) {
                BOOL nv12 = FALSE;
                vd->CheckVideoDecoderFormat(&g, DXGI_FORMAT_NV12, &nv12);
                result.push_back(nv12 ? std::string(p.name) : std::format("{} (no NV12 output)", p.name));
            }
        }
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

std::vector<std::string> MfHardwareEncoders() {
    std::vector<std::string> names;
    if (FAILED(::MFStartup(MF_VERSION, MFSTARTUP_LITE))) return names;
    const std::pair<GUID, const char*> subtypes[] = {
        {MFVideoFormat_H264, "H.264"}, {MFVideoFormat_HEVC, "HEVC"}, {MFVideoFormat_AV1, "AV1"}};
    for (const auto& [subtype, codec] : subtypes) {
        MFT_REGISTER_TYPE_INFO out{MFMediaType_Video, subtype};
        IMFActivate** activates = nullptr;
        UINT32 n = 0;
        if (SUCCEEDED(::MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                                  nullptr, &out, &activates, &n))) {
            for (UINT32 i = 0; i < n; ++i) {
                WCHAR* name = nullptr;
                UINT32 len = 0;
                if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &len))) {
                    names.push_back(std::format("{}: {}", codec, WideToUtf8(name)));
                    ::CoTaskMemFree(name);
                }
                activates[i]->Release();
            }
            ::CoTaskMemFree(activates);
        }
    }
    ::MFShutdown();
    return names;
}

void FillDisplayModes(const std::wstring& device, DisplayInfo& d) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (::EnumDisplaySettingsW(device.c_str(), ENUM_CURRENT_SETTINGS, &dm)) {
        d.refreshHz = dm.dmDisplayFrequency;
        d.bitsPerPixel = dm.dmBitsPerPel;
    }
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> best;
    for (DWORD i = 0; ::EnumDisplaySettingsW(device.c_str(), i, &dm); ++i) {
        auto& hz = best[{dm.dmPelsWidth, dm.dmPelsHeight}];
        hz = std::max<std::uint32_t>(hz, dm.dmDisplayFrequency);
    }
    for (auto it = best.rbegin(); it != best.rend() && d.topModes.size() < 8; ++it) {
        d.topModes.push_back({it->first.first, it->first.second, it->second});
    }
}

}  // namespace

std::string VendorName(std::uint32_t vendorId) {
    switch (vendorId) {
        case 0x10DE: return "NVIDIA";
        case 0x1002: case 0x1022: return "AMD";
        case 0x8086: return "Intel";
        case 0x1414: return "Microsoft";
        case 0x5143: return "Qualcomm";
        default: return std::format("0x{:04X}", vendorId);
    }
}

HardwareReport DetectHardware(bool probeEncoders) {
    HardwareReport r;
    r.cpuName = CpuBrand();
    r.logicalProcessors = ::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (::GlobalMemoryStatusEx(&mem)) r.totalPhysicalMemory = mem.ullTotalPhys;
    r.osVersion = OsVersion();

    ComPtr<IDXGIFactory1> factory;
    if (SUCCEEDED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            AdapterInfo info;
            info.name = WideToUtf8(desc.Description);
            info.vendorId = desc.VendorId;
            info.deviceId = desc.DeviceId;
            info.vendor = VendorName(desc.VendorId);
            info.dedicatedVideoMemory = desc.DedicatedVideoMemory;
            info.software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            LARGE_INTEGER umd{};
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd))) {
                info.driverVersion = std::format("{}.{}.{}.{}", HIWORD(umd.HighPart), LOWORD(umd.HighPart),
                                                 HIWORD(umd.LowPart), LOWORD(umd.LowPart));
            }
            if (!info.software) {
                if (auto ctx = platform::CreateD3D11Device(adapter.Get())) {
                    info.hwDecodeProfiles = DecodeProfiles(ctx->device.Get());
                    if (probeEncoders && desc.VendorId == 0x10DE) info.nvenc = encoder::ProbeNvenc(ctx->device.Get());
                }
            }
            r.adapters.push_back(std::move(info));

            ComPtr<IDXGIOutput> output;
            for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
                DXGI_OUTPUT_DESC od{};
                output->GetDesc(&od);
                if (!od.AttachedToDesktop) continue;
                DisplayInfo d;
                d.index = static_cast<std::uint32_t>(r.displays.size());
                d.deviceName = WideToUtf8(od.DeviceName);
                d.adapterName = WideToUtf8(desc.Description);
                d.left = od.DesktopCoordinates.left;
                d.top = od.DesktopCoordinates.top;
                d.width = static_cast<std::uint32_t>(od.DesktopCoordinates.right - od.DesktopCoordinates.left);
                d.height = static_cast<std::uint32_t>(od.DesktopCoordinates.bottom - od.DesktopCoordinates.top);
                MONITORINFO mi{sizeof(mi)};
                if (::GetMonitorInfoW(od.Monitor, &mi)) d.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
                ComPtr<IDXGIOutput6> o6;
                DXGI_OUTPUT_DESC1 od1{};
                if (SUCCEEDED(output.As(&o6)) && SUCCEEDED(o6->GetDesc1(&od1))) {
                    d.hdrActive = od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                }
                FillDisplayModes(od.DeviceName, d);
                r.displays.push_back(std::move(d));
            }
        }
    }
    r.mfHardwareVideoEncoders = MfHardwareEncoders();
    return r;
}

std::string FormatReport(const HardwareReport& r) {
    std::ostringstream s;
    s << "CPU:     " << r.cpuName << " (" << r.logicalProcessors << " logical processors)\n";
    s << "Memory:  " << std::format("{:.1f} GiB", r.totalPhysicalMemory / (1024.0 * 1024 * 1024)) << "\n";
    s << "OS:      " << r.osVersion << "\n\n";
    for (const auto& a : r.adapters) {
        s << "Adapter: " << a.name << (a.software ? " [software]" : "") << "\n";
        s << std::format("  vendor={} vendorId=0x{:04X} deviceId=0x{:04X} vram={} MiB driver={}\n", a.vendor, a.vendorId,
                         a.deviceId, a.dedicatedVideoMemory / (1024 * 1024), a.driverVersion);
        if (!a.hwDecodeProfiles.empty()) {
            s << "  hardware decode profiles (D3D11/DXVA):\n";
            for (const auto& p : a.hwDecodeProfiles) s << "    - " << p << "\n";
        }
        if (a.nvenc) {
            const auto& n = *a.nvenc;
            s << std::format("  NVENC: driver API {}.{}, OrbitStream built against {}.{}, session={}\n", n.driverMaxApiMajor,
                             n.driverMaxApiMinor, n.headerApiMajor, n.headerApiMinor, n.sessionOpened ? "OK" : "FAILED");
            if (!n.error.empty()) s << "    error: " << n.error << "\n";
            for (const auto& c : n.codecs) {
                if (!c.supported) {
                    s << std::format("    {:<5} not supported\n", ToString(c.codec));
                    continue;
                }
                s << std::format("    {:<5} max={}x{} bframes={} 10bit={} 444={} lossless={} intraRefresh={} engines={}\n",
                                 ToString(c.codec), c.maxWidth, c.maxHeight, c.maxBFrames, c.tenBit, c.yuv444, c.lossless,
                                 c.intraRefresh, c.encoderEngines);
            }
        }
        s << "\n";
    }
    for (const auto& d : r.displays) {
        s << std::format("Display {}: {} on '{}' {}x{} @ {} Hz, {} bpp, origin=({},{}){}{}\n", d.index, d.deviceName,
                         d.adapterName, d.width, d.height, d.refreshHz, d.bitsPerPixel, d.left, d.top,
                         d.primary ? " [primary]" : "", d.hdrActive ? " [HDR]" : "");
        s << "  modes:";
        for (const auto& m : d.topModes) s << std::format(" {}x{}@{}", m.width, m.height, m.refreshHz);
        s << "\n";
    }
    if (!r.mfHardwareVideoEncoders.empty()) {
        s << "\nMedia Foundation hardware encoders (informational, not used by OrbitStream yet):\n";
        for (const auto& e : r.mfHardwareVideoEncoders) s << "  - " << e << "\n";
    }
    return s.str();
}

std::string ToJson(const HardwareReport& r) {
    JsonWriter j;
    j.BeginObject();
    j.Field("cpu", r.cpuName).Field("logicalProcessors", r.logicalProcessors);
    j.Field("totalPhysicalMemory", r.totalPhysicalMemory).Field("os", r.osVersion);
    j.Key("adapters").BeginArray();
    for (const auto& a : r.adapters) {
        j.BeginObject();
        j.Field("name", a.name).Field("vendor", a.vendor).Field("vendorId", a.vendorId).Field("deviceId", a.deviceId);
        j.Field("dedicatedVideoMemory", a.dedicatedVideoMemory).Field("driverVersion", a.driverVersion);
        j.Field("software", a.software);
        j.Key("hwDecodeProfiles").BeginArray();
        for (const auto& p : a.hwDecodeProfiles) j.Value(p);
        j.EndArray();
        if (a.nvenc) {
            j.Key("nvenc").BeginObject();
            j.Field("sessionOpened", a.nvenc->sessionOpened).Field("error", a.nvenc->error);
            j.Field("driverApi", std::format("{}.{}", a.nvenc->driverMaxApiMajor, a.nvenc->driverMaxApiMinor));
            j.Key("codecs").BeginArray();
            for (const auto& c : a.nvenc->codecs) {
                j.BeginObject();
                j.Field("codec", ToString(c.codec)).Field("supported", c.supported);
                j.Field("maxWidth", c.maxWidth).Field("maxHeight", c.maxHeight).Field("maxBFrames", c.maxBFrames);
                j.Field("tenBit", c.tenBit).Field("yuv444", c.yuv444).Field("engines", c.encoderEngines);
                j.EndObject();
            }
            j.EndArray().EndObject();
        }
        j.EndObject();
    }
    j.EndArray();
    j.Key("displays").BeginArray();
    for (const auto& d : r.displays) {
        j.BeginObject();
        j.Field("index", d.index).Field("device", d.deviceName).Field("adapter", d.adapterName);
        j.Field("width", d.width).Field("height", d.height).Field("refreshHz", d.refreshHz);
        j.Field("primary", d.primary).Field("hdr", d.hdrActive);
        j.EndObject();
    }
    j.EndArray();
    j.EndObject();
    return j.Str();
}

}  // namespace orbit::diagnostics
