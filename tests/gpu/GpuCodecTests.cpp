// R7.0: offscreen NVENC H.264 / HEVC / AV1 on the Host GPU (no window, no display change, ~seconds of work,
// never a burn-in). Each test skips (not passes) when the GPU or the Windows decoder lacks the codec.
#include <gtest/gtest.h>
#include <mfapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <set>
#include <thread>
#include <vector>

#include "core/CodecNegotiation.h"
#include "decoder/MfH264Decoder.h"
#include "encoder/NvencEncoder.h"
#include "platform/D3D11.h"

using namespace orbit;
using platform::ComPtr;

namespace {

ComPtr<IDXGIAdapter1> NvidiaAdapter() {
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

// NAL unit types of an Annex-B stream (H.264: 5 bits; HEVC: 6 bits after the forbidden bit).
std::set<int> NalTypes(const std::vector<std::uint8_t>& b, bool hevc) {
    std::set<int> t;
    for (std::size_t i = 0; i + 3 < b.size(); ++i) {
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) {
            t.insert(hevc ? (b[i + 3] >> 1) & 0x3F : b[i + 3] & 0x1F);
            i += 2;
        }
    }
    return t;
}

// OBU types of an AV1 low-overhead bitstream (every OBU carries obu_size).
std::set<int> ObuTypes(const std::vector<std::uint8_t>& b) {
    std::set<int> t;
    std::size_t i = 0;
    while (i < b.size()) {
        const std::uint8_t h = b[i++];
        t.insert((h >> 3) & 0x0F);
        if (h & 0x04) ++i;  // extension header
        if (!(h & 0x02)) break;  // no size field: last OBU
        std::uint64_t size = 0;
        for (int k = 0; k < 8 && i < b.size(); ++k) {
            const std::uint8_t v = b[i++];
            size |= static_cast<std::uint64_t>(v & 0x7F) << (7 * k);
            if (!(v & 0x80)) break;
        }
        i += static_cast<std::size_t>(size);
    }
    return t;
}

// The in-band headers a decoder needs to join at this keyframe.
bool HasInBandHeaders(VideoCodec c, const std::vector<std::uint8_t>& b) {
    if (c == VideoCodec::AV1) return ObuTypes(b).contains(1);  // OBU_SEQUENCE_HEADER
    const auto t = NalTypes(b, c == VideoCodec::HEVC);
    if (c == VideoCodec::HEVC) return t.contains(32) && t.contains(33) && t.contains(34) && (t.contains(19) || t.contains(20));
    return t.contains(7) && t.contains(8) && t.contains(5);
}

class GpuCodec : public ::testing::TestWithParam<VideoCodec> {
protected:
    void SetUp() override {
        auto a = NvidiaAdapter();
        if (!a) GTEST_SKIP() << "no NVIDIA adapter";
        auto ctx = platform::CreateD3D11Device(a.Get());
        ASSERT_TRUE(ctx.has_value()) << ctx.error().Describe();
        d3d_ = *ctx;
        ASSERT_TRUE(SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_LITE)));
        mf_ = true;
        mask_ = encoder::NvencEncodeMask(encoder::ProbeNvenc(d3d_.device.Get()));
        if (!(mask_ & CodecMaskBit(GetParam()))) GTEST_SKIP() << "NVENC on this GPU does not list " << CodecDisplayName(GetParam());
    }
    void TearDown() override {
        if (mf_) ::MFShutdown();
    }

    // Grey frame with a moving white box, optionally overlaid with noise (to load the rate control).
    struct Source {
        platform::D3D11Context* d3d = nullptr;
        std::unique_ptr<platform::VideoProcessor> vp;
        ComPtr<ID3D11Texture2D> tex;
        std::vector<std::uint32_t> px;
        std::uint32_t w = 0, h = 0, seed = 0x12345678u;
        void Fill(int i, bool noise) {
            constexpr std::uint32_t kBox = 128;
            const std::uint32_t bx = (static_cast<std::uint32_t>(i) * 16) % (w - kBox), by = h / 2 - kBox / 2;
            for (auto& p : px) {
                if (noise) {
                    seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
                    p = 0xFF000000u | (seed & 0x00FFFFFFu);
                } else {
                    p = 0xFF808080u;
                }
            }
            for (std::uint32_t y = by; y < by + kBox; ++y)
                for (std::uint32_t x = bx; x < bx + kBox; ++x) px[static_cast<std::size_t>(y) * w + x] = 0xFFFFFFFFu;
            d3d->context->UpdateSubresource(tex.Get(), 0, nullptr, px.data(), w * 4, 0);
        }
    };
    Source MakeSource(std::uint32_t w, std::uint32_t h) {
        Source s;
        s.d3d = &d3d_;
        s.w = w;
        s.h = h;
        s.px.resize(static_cast<std::size_t>(w) * h);
        auto vp = platform::VideoProcessor::Create(d3d_.device.Get(), w, h, w, h, 60, platform::VideoProcessor::Space::RgbFull709,
                                                   platform::VideoProcessor::Space::YuvStudio709);
        EXPECT_TRUE(vp.has_value());
        if (vp) s.vp = std::move(*vp);
        auto t = platform::CreateTexture2D(d3d_.device.Get(), w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                                           D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
        EXPECT_TRUE(t.has_value());
        if (t) s.tex = std::move(*t);
        return s;
    }
    std::unique_ptr<encoder::NvencEncoder> MakeEncoder(std::uint32_t w, std::uint32_t h, std::uint32_t kbps) {
        encoder::EncoderSettings s;
        s.codec = GetParam();
        s.width = w;
        s.height = h;
        s.fps = 60;
        s.bitrateKbps = kbps;
        auto e = encoder::NvencEncoder::Create(d3d_.device.Get(), s);
        EXPECT_TRUE(e.has_value()) << (e ? "" : e.error().Describe());
        return e ? std::move(*e) : nullptr;
    }
    static bool EncodeOne(Source& src, encoder::NvencEncoder& enc, int i, bool key, bool noise, encoder::EncodedFrame& out) {
        src.Fill(i, noise);
        const Rect full{0, 0, static_cast<std::int32_t>(src.w), static_cast<std::int32_t>(src.h)};
        if (!src.vp->Blit(src.tex.Get(), 0, full, enc.InputTexture(), full)) return false;
        return enc.Encode(static_cast<std::uint64_t>(i), i * 16'667LL, key, out).has_value();
    }

    platform::D3D11Context d3d_;
    bool mf_ = false;
    std::uint8_t mask_ = 0;
};

const char* Tag(VideoCodec c) { return c == VideoCodec::HEVC ? "HEVC" : c == VideoCodec::AV1 ? "AV1" : "H264"; }

}  // namespace

TEST(GpuCodecProbe, NvencListsTheCodecsItAdvertises) {
    auto a = NvidiaAdapter();
    if (!a) GTEST_SKIP() << "no NVIDIA adapter";
    auto ctx = platform::CreateD3D11Device(a.Get());
    ASSERT_TRUE(ctx.has_value());
    const auto probe = encoder::ProbeNvenc(ctx->device.Get());
    ASSERT_TRUE(probe.sessionOpened) << probe.error;
    const std::uint8_t mask = encoder::NvencEncodeMask(probe);
    EXPECT_TRUE(mask & kCodecMaskH264);
    ASSERT_TRUE(SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_LITE)));
    const std::uint8_t dec = decoder::ProbeHardwareDecodeMask(ctx->device.Get());
    for (VideoCodec c : {VideoCodec::HEVC, VideoCodec::AV1}) {
        auto d = decoder::MfH264Decoder::Create(ctx->device.Get(), false, false, c);
        std::printf("[R70-GPU] %s decode: DXVA profile %s | Media Foundation decoder %s\n", std::string(CodecDisplayName(c)).c_str(),
                    decoder::HasDxvaDecodeProfile(ctx->device.Get(), c) ? "yes" : "no",
                    d ? "ok" : d.error().message.c_str());
    }
    ::MFShutdown();
    std::printf("[R70-GPU] NVENC encode: %s | this PC hardware decode: %s | Auto would pick: %s\n", CodecMaskText(mask).c_str(),
                CodecMaskText(dec).c_str(), std::string(CodecDisplayName(SelectCodec(mask, dec, CodecPreference::Auto).codec)).c_str());
}

// IDR at start and on demand, each carrying in-band headers (SPS/PPS, VPS/SPS/PPS, sequence header OBU).
TEST_P(GpuCodec, KeyframesCarryInBandHeaders) {
    constexpr std::uint32_t w = 1280, h = 720;
    auto src = MakeSource(w, h);
    auto enc = MakeEncoder(w, h, 10'000);
    ASSERT_TRUE(enc && src.vp && src.tex);
    int keyframes = 0;
    for (int i = 0; i < 40; ++i) {
        encoder::EncodedFrame f;
        ASSERT_TRUE(EncodeOne(src, *enc, i, i == 0 || i == 30, false, f));
        ASSERT_FALSE(f.data.empty());
        if (i == 0 || i == 30) {
            EXPECT_TRUE(f.keyframe) << "frame " << i;
            EXPECT_TRUE(HasInBandHeaders(GetParam(), f.data)) << Tag(GetParam()) << " frame " << i << " lacks in-band headers";
        } else {
            EXPECT_FALSE(f.keyframe) << "infinite GOP: frame " << i << " must not be a keyframe";
        }
        keyframes += f.keyframe ? 1 : 0;
    }
    EXPECT_EQ(keyframes, 2);
}

// SetBitrate reconfigures the running encoder (no re-init, no IDR): frame sizes follow the new budget.
TEST_P(GpuCodec, LiveBitrateChangeTakesEffect) {
    constexpr std::uint32_t w = 1280, h = 720;
    auto src = MakeSource(w, h);
    auto enc = MakeEncoder(w, h, 20'000);
    ASSERT_TRUE(enc && src.vp && src.tex);
    std::size_t bytesHi = 0, bytesLo = 0;
    for (int i = 0; i < 80; ++i) {
        if (i == 40) ASSERT_TRUE(enc->SetBitrate(5000).has_value());
        encoder::EncodedFrame f;
        ASSERT_TRUE(EncodeOne(src, *enc, i, i == 0, true, f));
        EXPECT_TRUE(i == 0 || !f.keyframe) << "a bitrate change must not force an IDR (frame " << i << ")";
        if (i >= 10 && i < 40) bytesHi += f.data.size();  // skip 10 frames each: rate control settles
        if (i >= 50) bytesLo += f.data.size();
    }
    const double hi = static_cast<double>(bytesHi) / 30.0;
    const double lo = static_cast<double>(bytesLo) / 30.0;
    const double pct = hi > 0.0 ? lo * 100.0 / hi : 0.0;
    std::printf("[R70-GPU] %s live bitrate: 20 Mbps avg %.0f B/frame -> 5 Mbps avg %.0f B/frame (%.0f pct)\n", Tag(GetParam()), hi, lo, pct);
    EXPECT_LT(lo, hi * 0.6);
    EXPECT_LT(lo, 5'000'000.0 / 8 / 60 * 1.6);  // within ~1.6x of the 5 Mbps per-frame budget
}

// 1080p60: two seconds of frames, one encode per 16.7 ms tick; p95 encode time must leave room in the frame.
TEST_P(GpuCodec, SustainsSixtyFpsCadenceAt1080p) {
    constexpr std::uint32_t w = 1920, h = 1080;
    auto src = MakeSource(w, h);
    auto enc = MakeEncoder(w, h, 20'000);
    ASSERT_TRUE(enc && src.vp && src.tex);
    std::vector<double> ms;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 120; ++i) {
        std::this_thread::sleep_until(t0 + std::chrono::microseconds(16'667LL * i));
        encoder::EncodedFrame f;
        ASSERT_TRUE(EncodeOne(src, *enc, i, i == 0, false, f));
        ms.push_back((f.encodeEndUs - f.encodeStartUs) / 1000.0);
    }
    const double wallS = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::sort(ms.begin(), ms.end());
    const double p50 = ms[ms.size() / 2], p95 = ms[ms.size() * 95 / 100], mx = ms.back();
    std::printf("[R70-GPU] %s 1080p60: 120 frames in %.2f s (%.1f fps) | encode p50 %.2f ms p95 %.2f ms max %.2f ms\n",
                Tag(GetParam()), wallS, 120 / wallS, p50, p95, mx);
    EXPECT_LT(p95, 16.67 / 2);  // NVENC + lock must use well under half a frame
    EXPECT_GT(120 / wallS, 57.0);
}

// NVENC -> Media Foundation DXVA on this PC (the RTX 5070 decodes all three when the Windows extensions are present).
TEST_P(GpuCodec, RoundTripThroughHardwareDecoder) {
    if (!(decoder::ProbeHardwareDecodeMask(d3d_.device.Get()) & CodecMaskBit(GetParam()))) {
        GTEST_SKIP() << "no hardware " << CodecDisplayName(GetParam()) << " decoder on this PC (Windows video extension missing?)";
    }
    constexpr std::uint32_t w = 1280, h = 720;
    auto src = MakeSource(w, h);
    auto enc = MakeEncoder(w, h, 10'000);
    auto dec = decoder::MfH264Decoder::Create(d3d_.device.Get(), false, false, GetParam());
    ASSERT_TRUE(enc && src.vp && src.tex);
    ASSERT_TRUE(dec.has_value()) << dec.error().Describe();
    EXPECT_EQ((*dec)->Codec(), GetParam());
    EXPECT_EQ((*dec)->Backend(), decoder::DecodeBackend::Hardware);
    int decoded = 0;
    std::uint32_t dw = 0, dh = 0;
    for (int i = 0; i < 30; ++i) {
        encoder::EncodedFrame f;
        ASSERT_TRUE(EncodeOne(src, *enc, i, i == 0, false, f));
        std::vector<decoder::DecodedFrame> out;
        auto st = (*dec)->Decode(f.data.data(), f.data.size(), i * 1000, out);
        ASSERT_TRUE(st.has_value()) << Tag(GetParam()) << " frame " << i << ": " << st.error().Describe();
        decoded += static_cast<int>(out.size());
        if (!out.empty()) {
            dw = out.back().width;
            dh = out.back().height;
        }
    }
    std::printf("[R70-GPU] %s round trip: 30 frames encoded, %d decoded by DXVA (%ux%u)\n", Tag(GetParam()), decoded, dw, dh);
    EXPECT_GE(decoded, 25);  // low-latency decoders may hold back at most a couple of pictures
    EXPECT_EQ(dw, w);
    EXPECT_EQ(dh, h);
}

INSTANTIATE_TEST_SUITE_P(R70, GpuCodec, ::testing::Values(VideoCodec::H264, VideoCodec::HEVC, VideoCodec::AV1),
                         [](const auto& info) { return std::string(Tag(info.param)); });
