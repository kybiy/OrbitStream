// R8.1 Stage 1 (RTX 5070): real WGC + FrameCadence(120) + NVENC at 1080p120 for H.264 / HEVC / AV1, then DXVA decode.
// Offscreen test window owned by this process; no real game, no input injection, no display mode change.
#include "GpuHostLoopHarness.h"

#include "decoder/MfH264Decoder.h"

namespace {
const char* Tag(VideoCodec c) { return c == VideoCodec::HEVC ? "HEVC" : c == VideoCodec::AV1 ? "AV1" : "H264"; }
class R81Gpu120Fps : public GpuCadence {};  // its own suite: the harness fixture lives in an anonymous namespace per file
}  // namespace

// A window presenting at 200 fps (>= the 120 fps target, like a 140-220 fps game on a 220 Hz monitor): the host loop
// must sustain 118.5-121 fps on EVERY attempt. NVENC is shared with whatever else encodes on this PC (screen sharing,
// recording), so the p95 < 4.5 ms check may take the best of 3 attempts; all attempts are printed.
TEST_F(R81Gpu120Fps, SustainedForAllCodecs) {
    std::printf("display refresh %.2f Hz\n", DisplayRefreshHz());
    PresentingWindow win;
    ASSERT_TRUE(win.Start(adapter_.Get(), 200.0));
    ::Sleep(300);
    for (VideoCodec c : {VideoCodec::H264, VideoCodec::HEVC, VideoCodec::AV1}) {
        double bestP95 = 1e9;
        for (int attempt = 1; attempt <= 3 && bestP95 >= 4.5; ++attempt) {
            const auto r = RunHostLoop(d3d_, win.Hwnd(), capture::kDefaultWgcMinUpdateIntervalUs, host::CadenceMode::PhaseLocked, 5.0, 120, c, 40000);
            ASSERT_GT(r.encoded, 0) << Tag(c);
            std::printf("[R81-GPU] %s 1080p120 @40 Mbps (attempt %d): wgc %.1f/s -> %.2f fps  interval p50 %.2f p95 %.2f max %.2f ms  NVENC avg %.2f p95 %.2f ms\n",
                        Tag(c), attempt, r.wgcPerSec, r.fps, r.p50, r.p95, r.maxMs, r.encodeMs, r.encodeP95Ms);
            EXPECT_GE(r.fps, 118.5) << Tag(c);
            EXPECT_LE(r.fps, 121.0) << Tag(c);
            bestP95 = std::min(bestP95, r.encodeP95Ms);
        }
        EXPECT_LT(bestP95, 4.5) << Tag(c);
    }
}

// NVENC -> DXVA for ~8 s per codec (~960 frames, 4x past the ~240 frames where the decoder used to block for good
// because nothing had called MFStartup). A watchdog turns any future hang into a failure instead of a stuck suite.
TEST_F(R81Gpu120Fps, EncodedStreamDecodesOnDxva) {
    std::atomic<std::int64_t> progressUs{NowUs()};
    std::jthread watchdog([&](std::stop_token st) {
        while (!st.stop_requested()) {
            ::Sleep(100);
            if (NowUs() - progressUs.load() > 20'000'000) {
                std::fprintf(stderr, "[R81-GPU] decode made no progress for 20 s: aborting\n");
                std::fflush(stderr);
                ::TerminateProcess(::GetCurrentProcess(), 3);
            }
        }
    });
    PresentingWindow win;
    ASSERT_TRUE(win.Start(adapter_.Get(), 200.0));
    ::Sleep(300);
    const auto mask = decoder::ProbeHardwareDecodeMask(d3d_.device.Get());
    for (VideoCodec c : {VideoCodec::H264, VideoCodec::HEVC, VideoCodec::AV1}) {
        if (!(mask & CodecMaskBit(c))) {
            std::printf("[R81-GPU] %s: no DXVA decoder on this PC, not covered\n", Tag(c));
            continue;
        }
        auto dec = decoder::MfH264Decoder::Create(d3d_.device.Get(), false, false, c);
        ASSERT_TRUE(dec.has_value()) << dec.error().Describe();
        int encoded = 0, decoded = 0, failed = 0;
        std::vector<double> decodeMs;
        const auto r = RunHostLoop(d3d_, win.Hwnd(), capture::kDefaultWgcMinUpdateIntervalUs, host::CadenceMode::PhaseLocked, 7.5, 120, c, 40000,
                                   [&](const encoder::EncodedFrame& f) {
                                       std::vector<decoder::DecodedFrame> out;
                                       const std::int64_t t0 = NowUs();
                                       auto st = (*dec)->Decode(f.data.data(), f.data.size(), encoded * 8333LL, out);
                                       decodeMs.push_back(static_cast<double>(NowUs() - t0) / 1000.0);
                                       ++encoded;
                                       if (!st) ++failed;
                                       decoded += static_cast<int>(out.size());
                                       progressUs = NowUs();
                                   });
        ASSERT_FALSE(decodeMs.empty()) << Tag(c);
        std::sort(decodeMs.begin(), decodeMs.end());
        std::printf("[R81-GPU] %s DXVA: %d encoded, %d decoded, %d errors, decode p50 %.2f p95 %.2f ms (loop %.1f fps)\n", Tag(c), encoded, decoded,
                    failed, decodeMs[decodeMs.size() / 2], decodeMs[decodeMs.size() * 95 / 100], r.fps);
        EXPECT_GE(encoded, 900) << Tag(c);
        EXPECT_EQ(failed, 0) << Tag(c);
        EXPECT_EQ(decoded, encoded) << Tag(c);
    }
}
