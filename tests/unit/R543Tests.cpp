// R5.4.3: why the Host stayed at 55 fps with a 100+ fps game on a 220 Hz monitor, and the fix.
//
// Root cause (measured on the real Host, see tests/gpu/GpuCadenceTests.cpp): Windows.Graphics.Capture paces each
// capture session by GraphicsCaptureSession::MinUpdateInterval, 16 ms by default. On a 220 Hz desktop the first
// refresh at least 16 ms after the previous delivered frame is the 4th one (18.18 ms), so WGC hands the Host at most
// 55.0 frames/s however fast the game renders. R5.4.1/R5.4.2 simulations assumed WGC delivered every composed frame.
//
// These tests model that delivery gate (validated against the real WGC numbers), a consumer that is blind while it
// converts + encodes for 3.0-3.5 ms, and 0-600 us wakeup jitter, and run the real FrameCadence on top.
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

#include "capture/WindowCapture.h"
#include "core/Config.h"
#include "core/Version.h"
#include "host/FrameCadence.h"

using namespace orbit;
using host::CadenceMode;
using host::FrameCadence;

namespace {

struct SimResult {
    double fps = 0, p50 = 0, p95 = 0, maxMs = 0, deliveredPerSec = 0;
    std::uint64_t delivered = 0, encodedFresh = 0, repeats = 0, lostDelivered = 0;
};

double Pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, static_cast<std::size_t>(p * static_cast<double>(v.size() - 1) + 0.5))];
}

// sourceFps: game render rate; refreshHz: Host desktop; minUpdateUs: WGC MinUpdateInterval (16000 = Windows default);
// encodeUs: [lo, hi] convert + NVENC time per encoded frame; jitterUs: extra wakeup latency of the capture thread.
SimResult Simulate(double sourceFps, double refreshHz, std::int64_t minUpdateUs, CadenceMode mode, std::int64_t encodeLoUs,
                   std::int64_t encodeHiUs, std::int64_t jitterUs, double seconds, std::uint32_t seed, int phaseUs = 0) {
    std::mt19937 rng(seed);
    std::uniform_int_distribution<std::int64_t> encDist(encodeLoUs, encodeHiUs), jitDist(0, std::max<std::int64_t>(jitterUs, 0));
    const double refreshUs = 1e6 / refreshHz;
    const std::int64_t t0 = 1'000'000 + phaseUs;
    std::int64_t lastV = -1'000'000;
    double gameUs = 0;
    auto vblankOf = [&](double us) { return static_cast<std::int64_t>(std::ceil(us / refreshUs)); };
    auto nextDelivery = [&]() {
        while (vblankOf(gameUs) <= lastV) gameUs += 1e6 / sourceFps;
        const std::int64_t gate = lastV + static_cast<std::int64_t>(std::ceil((static_cast<double>(minUpdateUs) - 300.0) / refreshUs));
        lastV = std::max(vblankOf(gameUs), gate);
        return t0 + static_cast<std::int64_t>(static_cast<double>(lastV) * refreshUs) + 300;  // +0.3 ms WGC callback
    };

    FrameCadence cad(1'000'000 / 60, mode);
    std::int64_t t = 1'000'000;
    cad.Reset(t);
    std::int64_t next = nextDelivery(), presented = 0;
    bool dirty = false;
    std::uint64_t pendingId = 0, lastEncodedId = 0, deliveredId = 0;
    const std::int64_t warm = t + 1'000'000, end = warm + static_cast<std::int64_t>(seconds * 1e6);
    std::vector<std::int64_t> ts;
    SimResult r;
    std::uint64_t deliveredWarm = 0, encodedFreshWarm = 0;
    while (t < end) {
        // AcquireUntilUs(min(WakeUs, now + 50 ms)): wakes on the WGC frame event or the deadline, plus jitter.
        const std::int64_t wake = std::min(cad.WakeUs(t, dirty, false), t + 50'000);
        t = std::max(t, std::min(next, wake)) + jitDist(rng);
        if (next <= t) {  // drain: only the newest delivered frame survives
            while (next <= t) {
                presented = next;
                ++deliveredId;
                if (t >= warm) ++deliveredWarm;
                next = nextDelivery();
            }
            pendingId = deliveredId;
            cad.OnNewImage(presented);
            dirty = true;
        }
        const auto d = cad.Decide(t, dirty, false);
        if (!d.encode) continue;
        const bool fresh = dirty;
        dirty = false;
        if (fresh && t >= warm && pendingId > lastEncodedId + 1 && lastEncodedId != 0) r.lostDelivered += pendingId - lastEncodedId - 1;
        if (fresh) lastEncodedId = pendingId;
        t += encDist(rng);  // blind while converting + encoding
        cad.OnEncoded(t, fresh, presented);
        if (t >= warm) {
            ts.push_back(t);
            if (fresh) ++encodedFreshWarm;
            if (d.repeat) ++r.repeats;
        }
    }
    std::vector<double> iv;
    for (std::size_t i = 1; i < ts.size(); ++i) iv.push_back(static_cast<double>(ts[i] - ts[i - 1]) / 1000.0);
    r.fps = ts.size() > 1 ? static_cast<double>(ts.size() - 1) * 1e6 / static_cast<double>(ts.back() - ts.front()) : 0;
    r.p50 = Pct(iv, 0.5);
    r.p95 = Pct(iv, 0.95);
    r.maxMs = Pct(iv, 1.0);
    r.delivered = deliveredWarm;
    r.deliveredPerSec = static_cast<double>(deliveredWarm) / seconds;
    r.encodedFresh = encodedFreshWarm;
    return r;
}

}  // namespace

// Before (Windows default 16 ms) vs after (1 ms) for 100-220 fps sources on 220 Hz, with 3.0-3.5 ms encode work.
TEST(R543Cadence, FastSourceOn220HzWithThreeMsEncodeBeforeAfter) {
    for (double src : {100.0, 110.0, 144.0, 165.0, 220.0}) {
        for (std::uint32_t seed : {1u, 2u, 3u}) {
            const int phase = static_cast<int>(seed) * 1700;
            const auto before = Simulate(src, 220.0, 16'000, CadenceMode::PhaseLocked, 3'000, 3'500, 600, 20.0, seed, phase);
            const auto after = Simulate(src, 220.0, capture::kDefaultWgcMinUpdateIntervalUs, CadenceMode::PhaseLocked, 3'000, 3'500, 600, 20.0, seed, phase);
            if (seed == 1) {
                std::printf("src %3.0f fps @220 Hz, encode 3.0-3.5 ms: before wgc %.1f/s -> %.2f fps (p50 %.2f p95 %.2f) | after wgc %.1f/s -> %.2f fps (p50 %.2f p95 %.2f max %.2f)\n",
                            src, before.deliveredPerSec, before.fps, before.p50, before.p95, after.deliveredPerSec, after.fps, after.p50,
                            after.p95, after.maxMs);
            }
            // The old configuration reproduces the field ceiling: ~55 fps, intervals of 4 refreshes (18.18 ms).
            EXPECT_NEAR(before.fps, 55.0, 0.6) << src;
            EXPECT_NEAR(before.p50, 18.18, 0.7) << src;
            // The fix: 60.0 +/- 0.5 fps, p95 <= 21 ms, never above the target.
            EXPECT_GE(after.fps, 59.5) << src;
            EXPECT_LE(after.fps, 60.5) << src;
            EXPECT_LE(after.p95, 21.0) << src;
        }
    }
}

// Other Host refresh rates with the fix: always 60 fps for fast sources.
TEST(R543Cadence, FastSourceOnOtherRefreshRates) {
    for (double hz : {120.0, 144.0, 165.0, 240.0}) {
        const auto r = Simulate(hz >= 144 ? 140.0 : 115.0, hz, capture::kDefaultWgcMinUpdateIntervalUs, CadenceMode::PhaseLocked, 3'000, 3'500, 600, 10.0, 7);
        EXPECT_GE(r.fps, 59.5) << hz;
        EXPECT_LE(r.fps, 60.5) << hz;
        EXPECT_LE(r.p95, 21.0) << hz;
    }
}

// A 60 fps game still gives 60.0 fps with every delivered frame encoded once (no drops, no repeats), also on 220 Hz.
TEST(R543Cadence, SixtyFpsSourceEncodesEveryFrameOnce) {
    for (double hz : {60.0, 144.0, 220.0}) {
        for (std::uint32_t seed : {11u, 12u}) {
            const auto r = Simulate(60.0, hz, capture::kDefaultWgcMinUpdateIntervalUs, CadenceMode::PhaseLocked, 3'000, 3'500, 600, 20.0, seed,
                                    static_cast<int>(seed) * 900);
            EXPECT_NEAR(r.fps, 60.0, 0.5) << hz;
            EXPECT_EQ(r.repeats, 0u);
            EXPECT_LE(r.lostDelivered, r.delivered / 200) << hz;  // <= 0.5 %
            EXPECT_GE(r.encodedFresh + r.delivered / 200, r.delivered) << hz;
        }
    }
    // With the Windows default a 60 fps game already lost frames on 220 Hz (13.6 ms gaps blocked by the 16 ms gate).
    const auto before = Simulate(60.0, 220.0, 16'000, CadenceMode::PhaseLocked, 3'000, 3'500, 600, 20.0, 11, 9'900);
    const auto after = Simulate(60.0, 220.0, capture::kDefaultWgcMinUpdateIntervalUs, CadenceMode::PhaseLocked, 3'000, 3'500, 600, 20.0, 11, 9'900);
    std::printf("60 fps game @220 Hz: before %.2f fps (wgc %.1f/s) | after %.2f fps (wgc %.1f/s)\n", before.fps, before.deliveredPerSec,
                after.fps, after.deliveredPerSec);
    EXPECT_LT(before.deliveredPerSec, after.deliveredPerSec);
    EXPECT_GE(after.fps, before.fps);
}

// capture_cadence = fixed (R5.4 tick) keeps working on top of the uncapped capture and never exceeds 60.
TEST(R543Cadence, FixedTickFallbackStillWorks) {
    const auto r = Simulate(144.0, 220.0, capture::kDefaultWgcMinUpdateIntervalUs, CadenceMode::FixedTick, 3'000, 3'500, 600, 10.0, 5);
    EXPECT_GT(r.fps, 55.0);
    EXPECT_LE(r.fps, 60.5);
}

TEST(R543Telemetry, CadenceWindowSummarisesRatesAndIntervals) {
    host::CadenceWindow w;
    w.Start(0, 100, 10, 2);
    std::int64_t t = 0;
    for (int i = 0; i < 600; ++i) {
        w.OnImage();
        w.OnImage();
        w.OnWait(12'000);
        t += (i % 3 == 2) ? 13'636 : 18'182;
        w.OnEncoded(t, 3'000, 200, false);
    }
    const auto s = w.Make(10'000'000, 100 + 2200, 10 + 1000, 2 + 3);
    EXPECT_NEAR(s.seconds, 10.0, 1e-9);
    EXPECT_NEAR(s.wgcPerSec, 220.0, 1e-6);
    EXPECT_NEAR(s.drainedPerSec, 100.0, 1e-6);
    EXPECT_NEAR(s.imagesPerSec, 120.0, 1e-6);
    EXPECT_NEAR(s.encodedFps, 60.0, 1e-6);
    EXPECT_EQ(s.emptySlots, 3u);
    EXPECT_NEAR(s.intervalP50Ms, 18.182, 1e-3);
    EXPECT_NEAR(s.intervalP95Ms, 18.182, 1e-3);
    EXPECT_NEAR(s.encodeMs, 3.0, 1e-9);
    EXPECT_NEAR(s.convertMs, 0.2, 1e-9);
    EXPECT_NEAR(s.waitMs, 12.0, 1e-9);
}

TEST(R543Config, WgcMinUpdateIntervalKey) {
    HostConfig c;
    EXPECT_EQ(c.video.wgcMinUpdateIntervalUs, 1000u);
    EXPECT_EQ(capture::kDefaultWgcMinUpdateIntervalUs, 1000);
    ASSERT_TRUE(ApplyHostSetting(c, "wgc_min_update_interval_us", "0").has_value());
    EXPECT_EQ(c.video.wgcMinUpdateIntervalUs, 0u);
    ASSERT_TRUE(ApplyHostSetting(c, "wgc_min_update_interval_us", "4000").has_value());
    EXPECT_EQ(c.video.wgcMinUpdateIntervalUs, 4000u);
    EXPECT_FALSE(ApplyHostSetting(c, "wgc_min_update_interval_us", "-5").has_value());
    EXPECT_FALSE(ApplyHostSetting(c, "wgc_min_update_interval_us", "2000000").has_value());
}

TEST(R543Version, BuildLabel) { EXPECT_EQ(kBuildLabel.substr(0, 1), "R"); }  // exact label: R70Version.BuildLabel
