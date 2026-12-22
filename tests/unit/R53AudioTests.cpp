// R5.3 Stage 1: audio jitter-buffer depth control (fix for the R5.2 latency ratchet / overflow drops).
//
// Reproducible synthetic model of the real path:
//   Host  : one 20 ms Opus packet per Host-clock period (optionally a few hundred ppm faster than the Client).
//   Net   : ordered (TCP-like) delivery with deterministic jitter and optional head-of-line stalls; packets
//           that would arrive during a stall are released together when it ends (burst).
//   Client: the AudioPlayback::Run loop: every 4 ms the device consumes 4 ms at the Client clock and the loop
//           tops the WASAPI padding back up to 20 ms, pulling packets from AudioJitterBuffer (silence if none).
// The same workload runs with DriftMode::LegacyR52 (before) and DriftMode::MinDepth (after).
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "audio/AudioPlayback.h"
#include "audio/OpusCodec.h"

namespace orbit {
namespace {

using audio::AudioJitterBuffer;

struct AudioSimConfig {
    int seconds = 60;
    double hostFasterPpm = 0.0;     // Host clock faster than Client by this many ppm
    std::int64_t jitterUs = 0;      // uniform +/- jitter (deterministic LCG)
    bool spikes = false;            // every 25th packet +35 ms (R5.2 Tailscale pattern)
    bool stalls = false;            // every 4 s a head-of-line stall of 40/80/120/160 ms (cycling)
    std::int64_t clumpUs = 0;       // deliver in clumps on this grid (TCP behind large video frames)
    AudioJitterBuffer::DriftMode mode = AudioJitterBuffer::DriftMode::MinDepth;
};

struct AudioSimResult {
    std::uint64_t underruns = 0, drops = 0, adjustments = 0;
    std::uint64_t dropsAfterWarmup = 0, underrunsAfterWarmup = 0, sourceGaps = 0;
    double avgDepthMs = 0, p95DepthMs = 0, maxDepthMs = 0, lastQuarterAvgMs = 0, trimmedMs = 0, finalTargetMs = 0;
};

AudioSimResult RunAudioSim(const AudioSimConfig& cfg) {
    // Before = the exact R5.2 AudioPlayback config (10/3/5, LegacyR52); after = the R5.3 AudioPlayback config.
    const bool legacy = cfg.mode == AudioJitterBuffer::DriftMode::LegacyR52;
    AudioJitterBuffer buf(legacy ? 10 : audio::AudioPlayback::kMaxFrames, legacy ? 3 : audio::AudioPlayback::kPrebuffer,
                          legacy ? 5 : audio::AudioPlayback::kMaxAdaptivePrebuffer);
    buf.SetDriftMode(cfg.mode);
    constexpr std::size_t kCh = audio::kOpusChannels;
    const std::size_t pktFloats = audio::kOpusFrameSamplesPerChannel * kCh;

    // Arrival schedule.
    const std::int64_t start = 1'000'000;
    const std::int64_t endUs = start + static_cast<std::int64_t>(cfg.seconds) * 1'000'000;
    const double hostPeriodUs = 20'000.0 / (1.0 + cfg.hostFasterPpm * 1e-6);
    std::uint32_t lcg = 12345u;
    auto rnd = [&lcg]() {
        lcg = lcg * 1664525u + 1013904223u;
        return static_cast<double>(lcg >> 8) / static_cast<double>(1u << 24);
    };
    static constexpr std::int64_t kStallLens[4] = {40'000, 80'000, 120'000, 160'000};
    std::vector<std::int64_t> arrivals, sends;
    std::int64_t prev = 0;
    for (int i = 0;; ++i) {
        const auto send = start + static_cast<std::int64_t>(i * hostPeriodUs);
        if (send > endUs) break;
        std::int64_t a = send + 30'000;
        if (cfg.jitterUs > 0) a += static_cast<std::int64_t>((rnd() * 2.0 - 1.0) * static_cast<double>(cfg.jitterUs));
        if (cfg.spikes && i % 25 == 12) a += 35'000;
        if (cfg.stalls) {
            const std::int64_t rel = a - start;
            const std::int64_t cycle = rel / 4'000'000;
            const std::int64_t stallStart = cycle * 4'000'000 + 2'000'000;
            const std::int64_t stallLen = kStallLens[cycle % 4];
            if (rel >= stallStart && rel < stallStart + stallLen) a = start + stallStart + stallLen;
        }
        if (cfg.clumpUs > 0) a = ((a + cfg.clumpUs - 1) / cfg.clumpUs) * cfg.clumpUs;
        a = std::max(a, prev);  // ordered (TCP) delivery
        prev = a;
        arrivals.push_back(a);
        sends.push_back(send);
    }

    AudioSimResult r;
    std::vector<double> depth;
    std::size_t hwFill = 0;  // frames queued in the device
    const std::size_t hwCap = 1920, hwTarget = 960, hwPerTick = 192;
    std::vector<float> current;
    std::size_t pos = 0;
    std::size_t next = 0;
    const std::int64_t warmupEnd = start + 10'000'000;
    std::uint64_t dropsAtWarmup = 0, underrunsAtWarmup = 0;
    bool warm = false;
    std::uint64_t lastGl = 0;
    const bool trace = std::getenv("R53_TRACE") != nullptr;
    for (std::int64_t now = start; now <= endUs; now += 4'000) {
        hwFill = hwFill > hwPerTick ? hwFill - hwPerTick : 0;
        while (next < arrivals.size() && arrivals[next] <= now) {
            buf.Push(std::vector<float>(pktFloats, 0.25f), arrivals[next], legacy ? 0 : sends[next]);
            ++next;
        }
        const std::size_t want = std::min(hwCap - hwFill, hwFill < hwTarget ? hwTarget - hwFill : 0);
        std::size_t written = 0;
        while (written < want) {
            if (pos >= current.size() / kCh) {
                if (!buf.Pop(current, now)) break;  // remainder is silence
                pos = 0;
            }
            const std::size_t n = std::min(want - written, current.size() / kCh - pos);
            written += n;
            pos += n;
        }
        hwFill += want;
        if (trace && buf.Underruns() + buf.SourceGaps() != lastGl) {
            lastGl = buf.Underruns() + buf.SourceGaps();
            std::printf("  starve t=%.3fs phaseInCycle=%.3fs target=%.0f trimmed=%.0f\n", (now - start) / 1e6,
                        ((now - start) % 4000000) / 1e6, buf.TargetBufferMs(), buf.TrimmedMs());
        }
        if (!warm && now >= warmupEnd) {
            warm = true;
            dropsAtWarmup = buf.Drops();
            underrunsAtWarmup = buf.Underruns();
        }
        if (now >= start + 2'000'000) depth.push_back(buf.BufferedMs());
    }
    r.underruns = buf.Underruns();
    r.sourceGaps = buf.SourceGaps();
    r.drops = buf.Drops();
    r.dropsAfterWarmup = r.drops - dropsAtWarmup;
    r.underrunsAfterWarmup = r.underruns - underrunsAtWarmup;
    r.adjustments = buf.DriftAdjustments();
    r.trimmedMs = buf.TrimmedMs();
    r.finalTargetMs = buf.TargetBufferMs();
    double sum = 0;
    for (double d : depth) sum += d;
    r.avgDepthMs = depth.empty() ? 0 : sum / static_cast<double>(depth.size());
    const std::size_t q = depth.size() * 3 / 4;
    double sumQ = 0;
    for (std::size_t i = q; i < depth.size(); ++i) sumQ += depth[i];
    r.lastQuarterAvgMs = depth.size() > q ? sumQ / static_cast<double>(depth.size() - q) : 0;
    auto sorted = depth;
    std::sort(sorted.begin(), sorted.end());
    r.p95DepthMs = sorted.empty() ? 0 : sorted[sorted.size() * 95 / 100];
    r.maxDepthMs = sorted.empty() ? 0 : sorted.back();
    return r;
}

void Print(const char* name, const AudioSimResult& r) {
    std::printf("[R53-AUDIO] %-34s glitches(starvations)=%llu [srcGapsMisclassified=%llu underruns=%llu] (after10s=%llu) overflowDrops=%llu (after10s=%llu) adj=%llu trimmed=%.0fms "
                "depth avg=%.1f p95=%.1f max=%.1f lastQuarterAvg=%.1f ms target=%.0f ms\n",
                name, static_cast<unsigned long long>(r.sourceGaps + r.underruns), static_cast<unsigned long long>(r.sourceGaps), static_cast<unsigned long long>(r.underruns), static_cast<unsigned long long>(r.underrunsAfterWarmup),
                static_cast<unsigned long long>(r.drops), static_cast<unsigned long long>(r.dropsAfterWarmup),
                static_cast<unsigned long long>(r.adjustments), r.trimmedMs, r.avgDepthMs, r.p95DepthMs, r.maxDepthMs,
                r.lastQuarterAvgMs, r.finalTargetMs);
}

TEST(R53Audio, SpliceTrimRemovesFramesWithoutDiscontinuity) {
    constexpr std::size_t n = audio::kOpusFrameSamplesPerChannel;
    std::vector<float> ramp(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        ramp[i * 2] = ramp[i * 2 + 1] = static_cast<float>(i) / static_cast<float>(n);  // slope 1/960 per frame
    }
    auto pcm = ramp;
    EXPECT_EQ(AudioJitterBuffer::SpliceTrim(pcm, 120), 120u);
    ASSERT_EQ(pcm.size(), (n - 120) * 2);
    // Largest step between consecutive output frames stays tiny (the jump of 120 frames is spread over the crossfade).
    float maxStep = 0;
    for (std::size_t i = 1; i < n - 120; ++i) maxStep = std::max(maxStep, std::fabs(pcm[i * 2] - pcm[(i - 1) * 2]));
    EXPECT_LT(maxStep, 4.0f / static_cast<float>(n));
    EXPECT_FLOAT_EQ(pcm.front(), ramp.front());
    EXPECT_FLOAT_EQ(pcm.back(), ramp.back());

    std::vector<float> constant(n * 2, 0.5f);
    EXPECT_EQ(AudioJitterBuffer::SpliceTrim(constant, 48), 48u);
    for (float v : constant) ASSERT_FLOAT_EQ(v, 0.5f);

    std::vector<float> tiny(100 * 2, 0.1f);
    EXPECT_EQ(AudioJitterBuffer::SpliceTrim(tiny, 48), 0u);  // too short: untouched
    EXPECT_EQ(tiny.size(), 200u);
}

TEST(R53Audio, DefaultConstructorKeepsFixedBufferBehavior) {
    AudioJitterBuffer buf;  // non-adaptive: depth controller disabled, as before
    const std::vector<float> pkt(audio::kOpusFrameSamplesPerChannel * audio::kOpusChannels, 0.25f);
    std::vector<float> out;
    std::int64_t t = 1'000'000;
    for (int i = 0; i < 5; ++i) buf.Push(pkt, t += 20'000);
    for (int i = 0; i < 300; ++i) {
        buf.Push(pkt, t += 20'000);
        ASSERT_TRUE(buf.Pop(out, t));
        ASSERT_EQ(out.size(), pkt.size());  // never shortened
    }
    EXPECT_EQ(buf.DriftAdjustments(), 0u);
    EXPECT_DOUBLE_EQ(buf.TrimmedMs(), 0.0);
}

TEST(R53Audio, StandingExcessIsPulledBackToTargetSmoothly) {
    AudioJitterBuffer buf(10, 3, 5);
    const std::vector<float> pkt(audio::kOpusFrameSamplesPerChannel * audio::kOpusChannels, 0.25f);
    std::vector<float> out;
    std::int64_t t = 1'000'000;
    for (int i = 0; i < 3; ++i) buf.Push(pkt, t += 20'000);
    ASSERT_TRUE(buf.Pop(out, t));
    for (int i = 0; i < 5; ++i) buf.Push(pkt, t += 1'000);  // a burst lands: +100 ms standing excess
    // Simulate a device that consumes by time: 20 ms per 20 ms, regardless of packet length.
    double deviceDebtMs = 0;
    for (int i = 0; i < 1000; ++i) {
        buf.Push(pkt, t += 20'000);
        deviceDebtMs += 20.0;
        while (deviceDebtMs >= 10.0) {
            ASSERT_TRUE(buf.Pop(out, t));
            deviceDebtMs -= static_cast<double>(out.size() / audio::kOpusChannels) * 1000.0 / audio::kOpusSampleRate;
        }
    }
    EXPECT_EQ(buf.Drops(), 0u);
    EXPECT_EQ(buf.Underruns(), 0u);
    EXPECT_GT(buf.TrimmedMs(), 60.0);
    EXPECT_LE(buf.BufferedMs(), 80.0 + 0.1);  // back inside the 60-80 ms band
}

TEST(R53Audio, SteadyStreamWithClockDriftStaysNearTargetWithoutDropsOrUnderruns) {
    AudioSimConfig cfg;
    cfg.seconds = 600;
    cfg.hostFasterPpm = 300.0;
    cfg.jitterUs = 8'000;
    cfg.mode = AudioJitterBuffer::DriftMode::LegacyR52;
    const auto before = RunAudioSim(cfg);
    cfg.mode = AudioJitterBuffer::DriftMode::MinDepth;
    const auto after = RunAudioSim(cfg);
    Print("steady+drift300ppm before(R5.2)", before);
    Print("steady+drift300ppm after(R5.3)", after);
    EXPECT_EQ(after.underruns, 0u);
    EXPECT_EQ(after.drops, 0u);
    EXPECT_LE(after.lastQuarterAvgMs, 80.0);
    EXPECT_LE(after.p95DepthMs, 100.0);
    EXPECT_LT(after.lastQuarterAvgMs, before.lastQuarterAvgMs);
}

TEST(R53Audio, JitterWithSpikesHasNoUnderrunsOrDrops) {
    AudioSimConfig cfg;
    cfg.seconds = 60;
    cfg.hostFasterPpm = 150.0;
    cfg.jitterUs = 12'000;
    cfg.spikes = true;
    cfg.mode = AudioJitterBuffer::DriftMode::LegacyR52;
    const auto before = RunAudioSim(cfg);
    cfg.mode = AudioJitterBuffer::DriftMode::MinDepth;
    const auto after = RunAudioSim(cfg);
    Print("jitter12ms+spikes35ms before(R5.2)", before);
    Print("jitter12ms+spikes35ms after(R5.3)", after);
    EXPECT_EQ(after.underrunsAfterWarmup, 0u);
    EXPECT_EQ(after.drops, 0u);
    EXPECT_LE(after.p95DepthMs, 120.0);
}

TEST(R53Audio, RecurringStallsKeepNeededCushionWithoutOverflowOrExtraGlitches) {
    AudioSimConfig cfg;
    cfg.seconds = 600;
    cfg.hostFasterPpm = 300.0;
    cfg.jitterUs = 8'000;
    cfg.stalls = true;
    cfg.mode = AudioJitterBuffer::DriftMode::LegacyR52;
    const auto before = RunAudioSim(cfg);
    cfg.mode = AudioJitterBuffer::DriftMode::MinDepth;
    const auto after = RunAudioSim(cfg);
    Print("stalls40-160ms+drift before(R5.2)", before);
    Print("stalls40-160ms+drift after(R5.3)", after);
    // Stalls of 120-160 ms every 4 s need a ~150 ms cushion; R5.3 keeps it (hold after underruns) instead of
    // trimming it away and re-starving, never overflows, and every starvation is now counted as an underrun.
    EXPECT_EQ(after.dropsAfterWarmup, 0u);
    EXPECT_EQ(after.sourceGaps, 0u);
    EXPECT_LE(after.underruns + after.sourceGaps, before.underruns + before.sourceGaps + 2);
    EXPECT_LE(after.maxDepthMs, 200.0);
}

}  // namespace
}  // namespace orbit

namespace orbit {
namespace {
TEST(R53Audio, ClumpedArrivalWithStallsAndDriftKeepsZeroSteadyStateOverflow) {
    AudioSimConfig cfg;
    cfg.seconds = 600;
    cfg.hostFasterPpm = 300.0;
    cfg.jitterUs = 8'000;
    cfg.stalls = true;
    cfg.clumpUs = 60'000;
    cfg.mode = AudioJitterBuffer::DriftMode::LegacyR52;
    const auto before = RunAudioSim(cfg);
    cfg.mode = AudioJitterBuffer::DriftMode::MinDepth;
    const auto after = RunAudioSim(cfg);
    Print("clump60ms+stalls+drift before(R5.2)", before);
    Print("clump60ms+stalls+drift after(R5.3)", after);
    // Audible events = starvations + whole-packet overflow drops. R5.3 converts overflow into crossfaded trims.
    EXPECT_EQ(after.dropsAfterWarmup, 0u);
    EXPECT_GT(before.dropsAfterWarmup, 0u);
    EXPECT_LE(after.underruns + after.sourceGaps + after.drops, before.underruns + before.sourceGaps + before.drops);
}
}  // namespace
}  // namespace orbit

namespace orbit {
namespace {
TEST(R53Audio, SourceTimestampClassifiesLongNetworkStallAsUnderrunAndRealSilenceAsGap) {
    AudioJitterBuffer buf(12, 3, 7);
    const std::vector<float> pkt(audio::kOpusFrameSamplesPerChannel * audio::kOpusChannels, 0.25f);
    std::vector<float> out;
    std::int64_t t = 1'000'000, src = 50'000'000;
    for (int i = 0; i < 3; ++i) buf.Push(pkt, t += 20'000, src += 20'000);
    while (buf.Pop(out, t)) {}
    // Network stall of 200 ms while the Host kept producing (source timestamps continuous): an underrun.
    buf.Push(pkt, t += 200'000, src += 20'000);
    EXPECT_EQ(buf.Underruns(), 1u);
    EXPECT_EQ(buf.SourceGaps(), 0u);
    EXPECT_EQ(buf.TargetPackets(), 4u);
    for (int i = 0; i < 4; ++i) buf.Push(pkt, t += 20'000, src += 20'000);
    while (buf.Pop(out, t)) {}
    // Game went silent for 2 s (source timestamp jumps): a source gap, target unchanged.
    buf.Push(pkt, t += 2'000'000, src += 2'000'000);
    EXPECT_EQ(buf.Underruns(), 1u);
    EXPECT_EQ(buf.SourceGaps(), 1u);
    EXPECT_EQ(buf.TargetPackets(), 4u);
}
}  // namespace
}  // namespace orbit
