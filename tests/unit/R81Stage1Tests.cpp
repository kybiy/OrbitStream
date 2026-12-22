// R8.1/R7.1 Stage 1: the capture->encode cadence at 60 / 90 / 120 fps on high-refresh (220 / 240 Hz) desktops.
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "host/FrameCadence.h"
#include "host/LiveStreamControl.h"

namespace orbit {
namespace {
using host::CadenceMode;
using host::FrameCadence;

struct Lcg {
    std::uint32_t s;
    double Uniform() {
        s = s * 1664525u + 1013904223u;
        return static_cast<double>(s >> 8) / 16777216.0;
    }
};

std::vector<std::int64_t> WgcArrivals(double gameFps, double refreshHz, std::int64_t durationUs, std::uint32_t seed, double jitterUs) {
    Lcg rng{seed};
    const double period = 1e6 / gameFps, vblank = 1e6 / refreshHz;
    std::vector<std::int64_t> out;
    for (double t = 1234.0; t < static_cast<double>(durationUs); t += period) {
        const double present = t + (rng.Uniform() * 2.0 - 1.0) * jitterUs;
        const auto arrival = static_cast<std::int64_t>(std::ceil(present / vblank) * vblank + 300.0);
        if (!out.empty() && arrival <= out.back()) continue;
        out.push_back(arrival);
    }
    return out;
}

struct Result {
    double fps = 0, p50 = 0, p95 = 0;
};

// Drives the real FrameCadence like CaptureEncodePipeline::Run; the encoder occupies the thread for encodeUs.
Result Simulate(int targetFps, const std::vector<std::int64_t>& arrivals, std::int64_t durationUs, std::int64_t encodeUs) {
    FrameCadence cad(1'000'000 / targetFps, CadenceMode::PhaseLocked);
    cad.Reset(0);
    std::vector<std::int64_t> enc;
    std::size_t next = 0;
    bool pending = false;
    std::int64_t pendingArrival = 0, now = 0;
    while (now < durationUs) {
        const std::int64_t wake = std::min(cad.WakeUs(now, pending, false), now + 50'000);
        const std::int64_t arrival = next < arrivals.size() ? arrivals[next] : INT64_MAX;
        now = std::max(now + 20, std::min(wake, arrival));
        while (next < arrivals.size() && arrivals[next] <= now) {
            pending = true;
            pendingArrival = now;
            cad.OnNewImage(now);
            ++next;
        }
        const auto d = cad.Decide(now, pending, false);
        if (!d.encode) continue;
        enc.push_back(now);
        cad.OnEncoded(now, !d.repeat, pendingArrival);
        pending = false;
        now += encodeUs;
    }
    Result r;
    std::vector<double> iv;
    for (std::size_t i = 1; i < enc.size(); ++i) iv.push_back(static_cast<double>(enc[i] - enc[i - 1]) / 1000.0);
    std::sort(iv.begin(), iv.end());
    if (!iv.empty()) {
        r.p50 = iv[iv.size() / 2];
        r.p95 = iv[static_cast<std::size_t>(0.95 * static_cast<double>(iv.size() - 1))];
    }
    r.fps = static_cast<double>(enc.size()) / (static_cast<double>(durationUs) / 1e6);
    return r;
}

}  // namespace

TEST(R81Stage1Cadence, Fps120OnHighRefreshMonitorsDoesNotQuantiseTo110) {
    struct Case { double game, hz; };
    const Case cases[] = {{140, 220}, {165, 220}, {200, 220}, {240, 220}, {144, 240}, {200, 240}, {240, 240}, {300, 240}};
    for (const auto& c : cases) {
        for (std::int64_t encodeUs : {1800, 2500}) {
            const auto a = WgcArrivals(c.game, c.hz, 20'000'000, 7, 300.0);
            const auto r = Simulate(120, a, 20'000'000, encodeUs);
            std::printf("[R81-CAD] game %.0f fps @ %.0f Hz, enc %.1f ms -> %.2f fps  p50 %.2f p95 %.2f ms\n", c.game, c.hz,
                        static_cast<double>(encodeUs) / 1000.0, r.fps, r.p50, r.p95);
            EXPECT_GE(r.fps, 118.0) << c.game << "@" << c.hz;
            EXPECT_LE(r.fps, 120.6) << c.game << "@" << c.hz;
        }
    }
}

TEST(R81Stage1Cadence, Fps90AndSixtyStayOnTarget) {
    for (double hz : {220.0, 240.0}) {
        for (int fps : {60, 90}) {
            const auto a = WgcArrivals(fps * 2.5, hz, 20'000'000, 3, 300.0);
            const auto r = Simulate(fps, a, 20'000'000, 2000);
            std::printf("[R81-CAD] target %d @ %.0f Hz -> %.2f fps p50 %.2f\n", fps, hz, r.fps, r.p50);
            EXPECT_GE(r.fps, fps - 1.2) << fps << "@" << hz;
            EXPECT_LE(r.fps, fps + 0.6) << fps << "@" << hz;
        }
    }
}

TEST(R81Stage1Cadence, GameBelowTargetIsNotInflated) {
    const auto a = WgcArrivals(100, 220, 20'000'000, 5, 300.0);
    const auto r = Simulate(120, a, 20'000'000, 2000);
    EXPECT_LE(r.fps, 101.0);
    EXPECT_GE(r.fps, 90.0);
}

}  // namespace orbit


namespace orbit {
TEST(R81Stage1Cadence, WindowReportsEncodeP95) {
    host::CadenceWindow w;
    w.Start(0, 0, 0, 0);
    for (int i = 1; i <= 100; ++i) w.OnEncoded(i * 8333, i <= 90 ? 2000 : 5000, 100, false);
    const auto s = w.Make(100 * 8333, 0, 0, 0);
    EXPECT_NEAR(s.encodedFps, 120.0, 0.1);
    EXPECT_NEAR(s.intervalP50Ms, 8.333, 0.001);
    EXPECT_NEAR(s.encodeMs, 2.3, 1e-6);
    EXPECT_NEAR(s.encodeP95Ms, 5.0, 1e-6);
}

TEST(R81Stage1Bitrate, HighFpsRaisesTheLiveCeilingWithinHostPolicy) {
    EXPECT_EQ(host::LiveBitrateCeilingKbps(20'000, 50'000, 60), 20'000u);   // 60 fps: unchanged
    EXPECT_EQ(host::LiveBitrateCeilingKbps(20'000, 50'000, 120), 50'000u);
    EXPECT_EQ(host::LiveBitrateCeilingKbps(20'000, 150'000, 90), 50'000u);  // never above 50 Mbps by itself
    EXPECT_EQ(host::LiveBitrateCeilingKbps(20'000, 30'000, 120), 30'000u);  // the local policy still wins
    EXPECT_EQ(host::LiveBitrateCeilingKbps(80'000, 50'000, 120), 80'000u);  // a higher Host setting is kept
}
}  // namespace orbit
