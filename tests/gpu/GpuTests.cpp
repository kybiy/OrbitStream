// Tests that require real hardware: an NVIDIA GPU with NVENC, hardware H.264
// decoding and an interactive desktop. Labelled "gpu" in CTest; they skip
// (not pass) when the hardware is missing.
#include <gtest/gtest.h>
#include <mfapi.h>
#include <psapi.h>

#include <vector>

#include "capture/DesktopDuplicator.h"
#include "capture/WindowCapture.h"
#include "core/Log.h"
#include "decoder/MfH264Decoder.h"
#include "diagnostics/HardwareInfo.h"
#include "encoder/NvencEncoder.h"
#include "platform/D3D11.h"

using namespace orbit;
using platform::ComPtr;

namespace {

ComPtr<IDXGIAdapter1> FindNvidiaAdapter() {
    ComPtr<IDXGIFactory1> f;
    if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return nullptr;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (d.VendorId == 0x10DE) return a;
    }
    return nullptr;
}

class GpuTest : public ::testing::Test {
protected:
    void SetUp() override {
        auto adapter = FindNvidiaAdapter();
        if (!adapter) GTEST_SKIP() << "no NVIDIA adapter";
        auto ctx = platform::CreateD3D11Device(adapter.Get());
        ASSERT_TRUE(ctx.has_value()) << ctx.error().Describe();
        d3d_ = *ctx;
        ASSERT_TRUE(SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_LITE)));
        mfStarted_ = true;
    }
    void TearDown() override {
        if (mfStarted_) ::MFShutdown();
    }
    platform::D3D11Context d3d_;
    bool mfStarted_ = false;
};

// Y' (studio range, BT.709) of an sRGB grey level.
int StudioLuma(int rgb) { return 16 + (219 * rgb + 127) / 255; }

struct RoundTripResult {
    int decodedFrames = 0;
    int boxLuma = 0, backgroundLuma = 0;
    std::uint32_t width = 0, height = 0;
    std::size_t totalBytes = 0;
    bool firstIsKeyframe = false;
};

RoundTripResult EncodeDecode(platform::D3D11Context& d3d, std::uint32_t w, std::uint32_t h, int frames, bool software = false) {
    RoundTripResult r;
    encoder::EncoderSettings s;
    s.width = w;
    s.height = h;
    s.fps = 60;
    s.bitrateKbps = 20000;
    auto enc = encoder::NvencEncoder::Create(d3d.device.Get(), s);
    EXPECT_TRUE(enc.has_value()) << (enc ? "" : enc.error().Describe());
    if (!enc) return r;
    auto vp = platform::VideoProcessor::Create(d3d.device.Get(), w, h, w, h, 60, platform::VideoProcessor::Space::RgbFull709,
                                               platform::VideoProcessor::Space::YuvStudio709);
    EXPECT_TRUE(vp.has_value());
    auto src = platform::CreateTexture2D(d3d.device.Get(), w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                                         D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    EXPECT_TRUE(src.has_value());
    auto dec = decoder::MfH264Decoder::Create(d3d.device.Get(), software, software);
    EXPECT_TRUE(dec.has_value()) << (dec ? "" : dec.error().Describe());
    if (!vp || !src || !dec) return r;

    constexpr int kBox = 128;
    std::vector<std::uint32_t> pixels(static_cast<std::size_t>(w) * h);
    decoder::DecodedFrame last;
    for (int i = 0; i < frames; ++i) {
        const std::uint32_t bx = (i * 16) % (w - kBox), by = h / 2 - kBox / 2;
        std::fill(pixels.begin(), pixels.end(), 0xFF808080u);  // grey 128
        for (std::uint32_t y = by; y < by + kBox; ++y)
            for (std::uint32_t x = bx; x < bx + kBox; ++x) pixels[static_cast<std::size_t>(y) * w + x] = 0xFFFFFFFFu;
        d3d.context->UpdateSubresource(src->Get(), 0, nullptr, pixels.data(), w * 4, 0);
        const Rect full{0, 0, static_cast<std::int32_t>(w), static_cast<std::int32_t>(h)};
        EXPECT_TRUE((*vp)->Blit(src->Get(), 0, full, (*enc)->InputTexture(), full).has_value());
        encoder::EncodedFrame ef;
        auto st = (*enc)->Encode(static_cast<std::uint64_t>(i), i * 1000, i == 0, ef);
        EXPECT_TRUE(st.has_value());
        if (i == 0) r.firstIsKeyframe = ef.keyframe;
        r.totalBytes += ef.data.size();
        std::vector<decoder::DecodedFrame> out;
        auto ds = (*dec)->Decode(ef.data.data(), ef.data.size(), i * 1000, out);
        EXPECT_TRUE(ds.has_value()) << (ds ? "" : ds.error().Describe());
        r.decodedFrames += static_cast<int>(out.size());
        if (!out.empty()) last = std::move(out.back());
    }
    if (!last.texture) return r;
    r.width = last.width;
    r.height = last.height;

    // Read back the luma of the last decoded picture and compare with what was drawn.
    D3D11_TEXTURE2D_DESC desc{};
    last.texture->GetDesc(&desc);
    desc.ArraySize = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    EXPECT_TRUE(SUCCEEDED(d3d.device->CreateTexture2D(&desc, nullptr, &staging)));
    d3d.context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, last.texture.Get(), last.subresource, nullptr);
    D3D11_MAPPED_SUBRESOURCE map{};
    EXPECT_TRUE(SUCCEEDED(d3d.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)));
    const int index = static_cast<int>(last.timestampUs / 1000);
    const std::uint32_t bx = (index * 16) % (w - kBox), by = h / 2 - kBox / 2;
    const auto* y = static_cast<const std::uint8_t*>(map.pData);
    r.boxLuma = y[static_cast<std::size_t>(by + kBox / 2) * map.RowPitch + bx + kBox / 2];
    r.backgroundLuma = y[static_cast<std::size_t>(20) * map.RowPitch + 20];
    d3d.context->Unmap(staging.Get(), 0);
    return r;
}

}  // namespace

TEST_F(GpuTest, HardwareDetectionReportsWorkingNvencAndH264Decode) {
    const auto report = diagnostics::DetectHardware(true);
    bool found = false;
    for (const auto& a : report.adapters) {
        if (a.vendorId != 0x10DE) continue;
        found = true;
        ASSERT_TRUE(a.nvenc.has_value());
        EXPECT_TRUE(a.nvenc->sessionOpened) << a.nvenc->error;
        bool h264 = false;
        for (const auto& c : a.nvenc->codecs) h264 |= (c.codec == VideoCodec::H264 && c.supported && c.maxWidth >= 1920);
        EXPECT_TRUE(h264);
        bool dec = false;
        for (const auto& p : a.hwDecodeProfiles) dec |= p.starts_with("H.264");
        EXPECT_TRUE(dec);
    }
    EXPECT_TRUE(found);
    EXPECT_FALSE(report.displays.empty());
}

TEST_F(GpuTest, NvencToMediaFoundationRoundTrip720p) {
    const auto r = EncodeDecode(d3d_, 1280, 720, 60);
    EXPECT_TRUE(r.firstIsKeyframe);
    EXPECT_GE(r.decodedFrames, 58);  // low-latency decoder: (almost) one picture per access unit
    EXPECT_EQ(r.width, 1280u);
    EXPECT_EQ(r.height, 720u);
    EXPECT_NEAR(r.boxLuma, StudioLuma(255), 12);
    EXPECT_NEAR(r.backgroundLuma, StudioLuma(128), 12);
}

TEST_F(GpuTest, NvencToMediaFoundationRoundTrip1080p) {
    const auto r = EncodeDecode(d3d_, 1920, 1080, 60);
    EXPECT_GE(r.decodedFrames, 58);
    EXPECT_EQ(r.width, 1920u);
    EXPECT_EQ(r.height, 1080u);  // cropped from the coded 1088 lines
    EXPECT_NEAR(r.boxLuma, StudioLuma(255), 12);
    EXPECT_NEAR(r.backgroundLuma, StudioLuma(128), 12);
}

TEST_F(GpuTest, EncoderRejectsUnsupportedSettingsWithClearError) {
    encoder::EncoderSettings s;
    s.width = 8192;  // beyond the H.264 limit reported by NVENC (4096)
    s.height = 4320;
    auto enc = encoder::NvencEncoder::Create(d3d_.device.Get(), s);
    ASSERT_FALSE(enc.has_value());
    EXPECT_EQ(enc.error().code, ErrorCode::NotSupported);
    EXPECT_NE(enc.error().message.find("max"), std::string::npos);
    // R7.0: HEVC / AV1 are real backends now; a codec the GPU does not list must still fail cleanly.
    const std::uint8_t mask = encoder::NvencEncodeMask(encoder::ProbeNvenc(d3d_.device.Get()));
    for (VideoCodec c : {VideoCodec::HEVC, VideoCodec::AV1}) {
        s = {};
        s.codec = c;
        auto e = encoder::NvencEncoder::Create(d3d_.device.Get(), s);
        if (mask & CodecMaskBit(c)) {
            EXPECT_TRUE(e.has_value()) << (e ? "" : e.error().Describe());
        } else {
            ASSERT_FALSE(e.has_value());
            EXPECT_EQ(e.error().code, ErrorCode::NotSupported);
        }
    }
}

TEST_F(GpuTest, RepeatedEncoderCreationDoesNotLeak) {
    auto sample = [] {
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        ::GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
        DWORD handles = 0;
        ::GetProcessHandleCount(::GetCurrentProcess(), &handles);
        return std::pair<std::size_t, DWORD>(pmc.PrivateUsage, handles);
    };
    encoder::EncoderSettings s;
    s.width = 1280;
    s.height = 720;
    for (int i = 0; i < 3; ++i) (void)encoder::NvencEncoder::Create(d3d_.device.Get(), s);  // warm-up (driver caches)
    const auto before = sample();
    for (int i = 0; i < 30; ++i) {
        auto e = encoder::NvencEncoder::Create(d3d_.device.Get(), s);
        ASSERT_TRUE(e.has_value());
    }
    const auto after = sample();
#if defined(ORBIT_ASAN_BUILD)
    // ASan keeps freed blocks in a quarantine (256 MiB by default) to detect
    // use-after-free, so private bytes legitimately grow here. Leaks are
    // checked by the non-sanitised builds; handles are still checked below.
    (void)before.first;
#else
    EXPECT_LT(after.first, before.first + 32ull * 1024 * 1024) << "private bytes grew";
#endif
    EXPECT_LT(after.second, before.second + 50) << "handle count grew";
}

TEST_F(GpuTest, DesktopDuplicationCapturesTheDesktop) {
    auto out = platform::FindOutput(0);
    ASSERT_TRUE(out.has_value());
    auto ctx = platform::CreateD3D11Device(out->adapter.Get());
    ASSERT_TRUE(ctx.has_value());
    auto dup = capture::DesktopDuplicator::Create(ctx->device.Get(), *out);
    if (!dup && dup.error().code == ErrorCode::Unavailable) GTEST_SKIP() << "secure desktop / locked session";
    ASSERT_TRUE(dup.has_value()) << dup.error().Describe();
    // The first AcquireNextFrame always returns the current desktop image.
    bool gotImage = false;
    for (int i = 0; i < 20 && !gotImage; ++i) {
        auto r = (*dup)->Acquire(100);
        ASSERT_TRUE(r.has_value()) << r.error().Describe();
        gotImage = r->newImage;
    }
    EXPECT_TRUE(gotImage);
    EXPECT_EQ((*dup)->Width(), static_cast<std::uint32_t>(out->desc.DesktopCoordinates.right - out->desc.DesktopCoordinates.left));
}

TEST_F(GpuTest, WindowCaptureCapturesOnlyTargetWindowAndStopsOnClose) {
    const HINSTANCE inst = ::GetModuleHandleW(nullptr);
    const wchar_t* cls = L"OrbitWgcTestWindow";
    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = inst;
    wc.hbrBackground = ::CreateSolidBrush(RGB(20, 180, 90));
    wc.lpszClassName = cls;
    ::RegisterClassW(&wc);

    RECT rc{0, 0, 320, 240};
    ::AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
    HWND hwnd = ::CreateWindowExW(0, cls, L"OrbitWgcTarget", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 120, 120,
                                  rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, inst, nullptr);
    ASSERT_NE(hwnd, nullptr);
    auto pump = [] {
        MSG msg{};
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
    };
    pump();
    ::Sleep(120);
    pump();

    auto wcCap = capture::WindowCapture::Create(d3d_.device.Get(), hwnd, false);
    if (!wcCap && wcCap.error().code == ErrorCode::NotSupported) GTEST_SKIP() << "WGC unsupported";
    ASSERT_TRUE(wcCap.has_value()) << wcCap.error().Describe();

    bool gotFrame = false;
    for (int i = 0; i < 30 && !gotFrame; ++i) {
        pump();
        auto fr = (*wcCap)->Acquire(100);
        ASSERT_TRUE(fr.has_value()) << fr.error().Describe();
        gotFrame = fr->newImage;
    }
    EXPECT_TRUE(gotFrame);
    EXPECT_TRUE((*wcCap)->HasImage());
    EXPECT_GE((*wcCap)->Width(), 300u);
    EXPECT_GE((*wcCap)->Height(), 220u);

    auto vp = platform::VideoProcessor::Create(d3d_.device.Get(), (*wcCap)->Width(), (*wcCap)->Height(), 640, 360,
                                               60, platform::VideoProcessor::Space::RgbFull709,
                                               platform::VideoProcessor::Space::YuvStudio709);
    ASSERT_TRUE(vp.has_value()) << vp.error().Describe();
    auto nv12Out = platform::CreateTexture2D(d3d_.device.Get(), 640, 360, DXGI_FORMAT_NV12, D3D11_BIND_RENDER_TARGET);
    ASSERT_TRUE(nv12Out.has_value()) << nv12Out.error().Describe();
    const auto blit = (*vp)->Blit((*wcCap)->Texture(), 0,
                                  {0, 0, static_cast<int>((*wcCap)->Width()), static_cast<int>((*wcCap)->Height())},
                                  nv12Out->Get(), {0, 0, 640, 360});
    EXPECT_TRUE(blit.has_value()) << blit.error().Describe();

    ::DestroyWindow(hwnd);
    pump();
    auto afterClose = (*wcCap)->Acquire(200);
    ASSERT_FALSE(afterClose.has_value());
    EXPECT_EQ(afterClose.error().code, ErrorCode::Closed);
    if (wc.hbrBackground) ::DeleteObject(wc.hbrBackground);
    ::UnregisterClassW(cls, inst);
}

// R4: the CPU decoding fallback (older PCs without a usable DXVA H.264 configuration).
TEST_F(GpuTest, NvencToSoftwareDecoderRoundTrip1080p) {
    const auto r = EncodeDecode(d3d_, 1920, 1080, 60, true);
    EXPECT_TRUE(r.firstIsKeyframe);
    EXPECT_GE(r.decodedFrames, 58);
    EXPECT_EQ(r.width, 1920u);
    EXPECT_EQ(r.height, 1080u);
    EXPECT_NEAR(r.boxLuma, StudioLuma(255), 12);
    EXPECT_NEAR(r.backgroundLuma, StudioLuma(128), 12);
}
