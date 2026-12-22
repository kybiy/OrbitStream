// R8.1 Stage 2: UDP-GCM transport and ABR scaled to 90 / 120 fps, with the 1164 B and the Direct-P2P 1380 B budgets.
// Loopback only.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "core/Clock.h"
#include "network/AdaptiveBitrate.h"
#include "network/SendScheduler.h"
#include "network/Socket.h"
#include "network/UdpTransport.h"

namespace orbit {
namespace {
namespace udp = net::udp;

double Pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[static_cast<std::size_t>(p * static_cast<double>(v.size() - 1))];
}

// payload = n u32 | sentUs i64 | pattern(n)
std::vector<std::uint8_t> MakePayload(std::uint32_t n, std::size_t size) {
    std::vector<std::uint8_t> b(std::max<std::size_t>(size, 16));
    std::uint32_t x = n * 2654435761u + 1u;
    for (std::size_t i = 12; i < b.size(); ++i) {
        x = x * 1664525u + 1013904223u;
        b[i] = static_cast<std::uint8_t>(x >> 24);
    }
    std::memcpy(b.data(), &n, 4);
    return b;
}

bool PayloadIntact(const std::vector<std::uint8_t>& got, std::uint32_t& n, std::int64_t& sentUs) {
    if (got.size() < 16) return false;
    std::memcpy(&n, got.data(), 4);
    std::memcpy(&sentUs, got.data() + 4, 8);
    const auto want = MakePayload(n, got.size());
    return std::equal(got.begin() + 12, got.end(), want.begin() + 12);
}
}  // namespace

TEST(R81Pacer, SpansFollowTheFrameIntervalForBothBudgets) {
    for (std::uint32_t fps : {60u, 90u, 120u}) {
        const double t = 1e6 / fps;
        for (std::size_t dg : {udp::kMaxPlaintext, udp::kMaxDirectPlaintext}) {
            udp::PaceConfig c;
            c.fps = fps;
            c.bitrateKbps = 45'000;
            const auto p = udp::ComputePaceSchedule(400, dg, false, c);    // absurdly large P-frame: hits the budget
            const auto k = udp::ComputePaceSchedule(1000, dg, true, c);
            EXPECT_LE(static_cast<double>(p.back()), 0.45 * t + 1) << fps << "/" << dg;
            EXPECT_GE(static_cast<double>(p.back()), 0.40 * t) << fps << "/" << dg;
            EXPECT_LE(static_cast<double>(k.back()), std::min(16'000.0, t) + 1) << fps << "/" << dg;
            EXPECT_TRUE(std::is_sorted(p.begin(), p.end()));
            // An average 45 Mbps frame leaves at 4x the bitrate: about a quarter of the interval.
            const auto avg = udp::ComputePaceSchedule(45'000'000 / 8 / fps / dg, dg, false, c);
            EXPECT_LE(static_cast<double>(avg.back()), 0.30 * t) << fps << "/" << dg;
        }
    }
}

TEST(R81Limits, SixtyIsUntouchedAndHighFpsScales) {
    const udp::ReassemblyLimits base;
    const auto s = udp::LimitsForFps(base, 60, 40'000);
    EXPECT_EQ(s.maxFramesInFlight, base.maxFramesInFlight);
    EXPECT_EQ(s.nackDeadlineUs, base.nackDeadlineUs);
    EXPECT_EQ(s.reorderWaitUs, base.reorderWaitUs);
    EXPECT_EQ(s.nackDelayUs, base.nackDelayUs);
    EXPECT_EQ(s.maxAgeUs, base.maxAgeUs);
    for (std::uint32_t fps : {90u, 120u}) {
        for (std::int64_t rtt : {1'000, 12'000, 50'000, 120'000, 200'000}) {
            const auto l = udp::LimitsForFps(base, fps, rtt);
            const std::int64_t t = 1'000'000 / fps;
            EXPECT_GE(l.maxFramesInFlight, 16u);
            EXPECT_LE(l.maxFramesInFlight, 32u);
            // Nothing waiting for a retransmission can be pushed out by the frames arriving behind it.
            EXPECT_LE(l.nackDeadlineUs / t + 2, static_cast<std::int64_t>(l.maxFramesInFlight)) << fps << " rtt " << rtt;
            EXPECT_LT(l.reorderWaitUs, base.reorderWaitUs);
            EXPECT_LT(l.nackDelayUs, base.nackDelayUs);
            if (rtt <= 120'000) EXPECT_GE(l.nackDeadlineUs, rtt + 25'000) << fps << " rtt " << rtt;  // one NACK round trip still fits
        }
    }
    EXPECT_EQ(udp::LimitsForFps(base, 120, 12'000).maxFramesInFlight, 16u);

    EXPECT_EQ(udp::RetransmitLimitsForFps(60).maxFrames, 32u);
    EXPECT_EQ(udp::RetransmitLimitsForFps(60).maxBytes, 6u * 1024u * 1024u);
    EXPECT_EQ(udp::RetransmitLimitsForFps(120).maxFrames, 64u);
    EXPECT_EQ(udp::RetransmitLimitsForFps(120).maxBytes, 12u * 1024u * 1024u);
    EXPECT_EQ(udp::RetransmitLimitsForFps(120).maxAgeUs, 250'000);
    EXPECT_DOUBLE_EQ(udp::NackResendRateForFps(60), 1500.0);
    EXPECT_DOUBLE_EQ(udp::NackResendRateForFps(90), 2250.0);
    EXPECT_DOUBLE_EQ(udp::NackResendRateForFps(120), 3000.0);
}

TEST(R81Limits, RetransmitRingHolds250MsAt120Fps) {
    udp::RetransmitBuffer b(udp::RetransmitLimitsForFps(120));
    const std::vector<std::vector<std::uint8_t>> frags(35, std::vector<std::uint8_t>(1380));
    std::int64_t now = 1'000'000;
    for (std::uint32_t id = 1; id <= 120; ++id, now += 8'333) b.Store(id, frags, now);
    EXPECT_GE(b.Frames(), 29u);
    EXPECT_LE(b.Frames(), 32u);  // the age cap decides, not the frame or byte cap
}

TEST(R81Limits, SocketBuffersAreEightAndFourMiB) {
    net::WinsockScope wsa;
    auto s = udp::UdpSocket::Bind("127.0.0.1", 0);
    ASSERT_TRUE(s.has_value());
    EXPECT_GE((*s)->RcvBufBytes(), 8 * 1024 * 1024);
    EXPECT_GE((*s)->SndBufBytes(), 4 * 1024 * 1024);
}

TEST(R81Limits, SendQueueHoldsAboutFiftyMsOfVideo) {
    net::CodecAwareVideoQueue<int> q(3);
    q.SetCapacity(6);
    EXPECT_TRUE(q.Offer(0, true, 1).admitted);
    for (int i = 1; i < 6; ++i) EXPECT_TRUE(q.Offer(i, false, 1).admitted) << i;
    EXPECT_EQ(q.Offer(6, false, 1).droppedQueueFull, 7u);  // bounded as before, chain broken until an IDR
}

// 1080p120 at 45 Mbps over real loopback sockets, 1 % loss + reordering on the client, both MTU budgets.
TEST(R81Transport, Burst120FpsSurvivesLossAndReordering) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    for (std::size_t budget : {udp::kMaxDirectPlaintext, udp::kMaxPlaintext}) {
        SCOPED_TRACE(budget);
        auto server = udp::UdpMediaServer::Create("127.0.0.1", {});
        ASSERT_TRUE(server.has_value());
        auto& srv = **server;
        srv.SetPeerV2(true);
        srv.SetPayloadBudget(budget);
        udp::PaceConfig pc;
        pc.fps = 120;
        pc.bitrateKbps = 45'000;
        srv.SetPacing(pc);

        std::mutex mu;
        std::vector<double> latencyMs;
        std::atomic<int> delivered{0}, corrupt{0}, outOfOrder{0};
        std::uint32_t lastN = 0;
        std::atomic<bool> wantKey{false};
        udp::UdpMediaClient::Callbacks cb;
        cb.onVideo = [&](std::vector<std::uint8_t> p, bool) {
            std::uint32_t n = 0;
            std::int64_t sent = 0;
            if (!PayloadIntact(p, n, sent)) {
                ++corrupt;
                return;
            }
            if (n <= lastN) ++outOfOrder;
            lastN = n;
            std::lock_guard lock(mu);
            latencyMs.push_back(static_cast<double>(NowUs() - sent) / 1000.0);
            ++delivered;
        };
        cb.onVideoLoss = [&] { wantKey = true; };
        auto offer = srv.Offer();
        offer.flags |= net::kUdpOfferFlagV2;
        udp::ReassemblyLimits lim;
        lim.startAwaitingKeyframe = true;
        lim.nackEnabled = true;
        auto client = udp::UdpMediaClient::Create("127.0.0.1", offer, std::move(cb), lim);
        ASSERT_TRUE(client.has_value());
        ASSERT_TRUE((*client)->Probe(2000).has_value());
        (*client)->SetTargetFps(120);
        (*client)->SetRttUs(1'000);
        (*client)->ActivateVideo(NowUs());
        (*client)->TestImpairment().lossPerMille = 10;
        (*client)->TestImpairment().reorderPerMille = 20;

        constexpr std::uint32_t kFrames = 720;  // 6 s
        const std::vector<std::uint8_t> none;
        const std::int64_t t0 = NowUs();
        int keys = 0;
        for (std::uint32_t n = 1; n <= kFrames; ++n) {
            const std::int64_t due = t0 + static_cast<std::int64_t>(n) * 1'000'000 / 120;
            while (NowUs() < due) std::this_thread::sleep_for(std::chrono::microseconds(500));
            const bool key = n == 1 || wantKey.exchange(false);
            keys += key;
            auto p = MakePayload(n, key ? 140'000 : 40'000 + (n * 7919u) % 14'000);
            const std::int64_t now = NowUs();
            std::memcpy(p.data() + 4, &now, 8);
            ASSERT_TRUE(srv.SendVideo(none, p, key).has_value()) << n;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto cs = (*client)->Stats();
        const auto ss = srv.Stats();
        (*client)->Stop();
        srv.Stop();
        std::lock_guard lock(mu);
        const double p50 = Pct(latencyMs, 0.5), p95 = Pct(latencyMs, 0.95);
        std::printf("[R81-UDP] budget %zu: %d/%u frames, %d corrupt, lost dgrams %llu, FEC %llu, NACK %llu, evicted %llu, IDRs %d, latency p50 %.2f p95 %.2f ms, max spread %.2f ms\n",
                    budget, delivered.load(), kFrames, corrupt.load(), static_cast<unsigned long long>(cs.lostDatagrams),
                    static_cast<unsigned long long>(cs.fecRecovered), static_cast<unsigned long long>(cs.nackRecoveredFragments),
                    static_cast<unsigned long long>(cs.incompleteEvicted), keys, p50, p95, static_cast<double>(ss.maxPaceSpreadUs) / 1000.0);
        EXPECT_GE(delivered.load(), static_cast<int>(kFrames * 99 / 100));
        EXPECT_EQ(corrupt.load(), 0);
        EXPECT_EQ(outOfOrder.load(), 0);
        EXPECT_GT(cs.lostDatagrams, 0u);  // the impairment was really on
        EXPECT_GT(cs.fecRecovered + cs.nackRecoveredFragments, 0u);
        EXPECT_EQ(cs.incompleteEvicted, 0u);
        EXPECT_LE(ss.maxPaceSpreadUs, 8'400);
        EXPECT_LT(p50, 8.34);  // on average a frame is out and reassembled before the next one is due
    }
}

TEST(R81Abr, RangeAndStepsScaleAt120Fps) {
    const auto sixty = net::MakeAbrConfig(true, 15'000, 1920, 1080, 60);
    EXPECT_EQ(sixty.minBitrateKbps, 2500u);
    const auto c = net::MakeAbrConfig(true, 45'000, 1920, 1080, 120);
    EXPECT_EQ(c.minBitrateKbps, 8'000u);
    EXPECT_EQ(c.maxBitrateKbps, 45'000u);
    EXPECT_EQ(net::MakeAbrConfig(true, 50'000, 2560, 1440, 120).minBitrateKbps, 10'000u);
    EXPECT_EQ(net::MakeAbrConfig(true, 12'000, 1920, 1080, 120).minBitrateKbps, 7'200u);  // always some room below the ceiling
    EXPECT_EQ(net::MakeAbrConfig(true, 2'000, 1920, 1080, 120).minBitrateKbps, 2'000u);

    net::AdaptiveBitrateController abr(c);
    net::AbrSample bad;
    bad.rttMs = 12;
    bad.droppedQueueFullDelta = 1;
    for (int i = 0; i < 80; ++i) (void)abr.Tick(bad);
    EXPECT_EQ(abr.CurrentBitrateKbps(), 8'000u);
    net::AbrSample good;
    good.rttMs = 12;
    for (int i = 0; i < 1200; ++i) (void)abr.Tick(good);
    EXPECT_EQ(abr.CurrentBitrateKbps(), 45'000u);

    // Three queued frames are 25 ms at 120 fps: not congestion. At 60 fps two frames still are.
    net::AdaptiveBitrateController a120(c), a60(sixty);
    net::AbrSample q;
    q.rttMs = 12;
    q.sendQueueDepth = 3;
    const auto start120 = a120.CurrentBitrateKbps(), start60 = a60.CurrentBitrateKbps();
    for (int i = 0; i < 4; ++i) {
        (void)a120.Tick(q);
        (void)a60.Tick(q);
    }
    EXPECT_GE(a120.CurrentBitrateKbps(), start120);
    EXPECT_LT(a60.CurrentBitrateKbps(), start60);
}

TEST(R81Abr, BottleneckUsesThe120FpsBudget) {
    net::PipelineBottleneckSample s;
    s.targetFps = 120;
    s.captureFps = s.encodedFps = s.receivedFps = s.decodedFps = s.renderedFps = 120;
    s.encodeMs = 2;
    s.decodeMs = 7;
    EXPECT_EQ(net::ClassifyPipelineBottleneck(s), net::PipelineBottleneck::Decoding);
    s.decodeMs = 5;
    EXPECT_EQ(net::ClassifyPipelineBottleneck(s), net::PipelineBottleneck::None);
    s.targetFps = 60;
    s.captureFps = s.encodedFps = s.receivedFps = s.decodedFps = s.renderedFps = 60;
    s.decodeMs = 7;  // fine at 60 fps, as before
    EXPECT_EQ(net::ClassifyPipelineBottleneck(s), net::PipelineBottleneck::None);
}

}  // namespace orbit
