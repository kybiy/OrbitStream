#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "client/ClientShell.h"
#include "core/Clock.h"
#include "core/FramePacer.h"
#include "host/StreamServer.h"
#include "network/AdaptiveBitrate.h"
#include "network/Handshake.h"
#include "network/NetworkMetrics.h"
#include "network/VideoQueue.h"
#include "security/Tls.h"

namespace orbit {
namespace {

TEST(R51NetworkMetrics, RttJitterDecaysCleanlyOnStableLink) {
    net::RttJitterEstimator est(0.125);
    // 10 stable ticks at 20 ms -> jitter stays 0
    for (int i = 0; i < 10; ++i) est.AddRttUs(20'000);
    EXPECT_DOUBLE_EQ(est.JitterMs(), 0.0);
    EXPECT_DOUBLE_EQ(est.MinRttMs(), 20.0);

    // Single transient 60 ms spike
    est.AddRttUs(60'000);
    EXPECT_GT(est.JitterMs(), 4.0);
    const double peak = est.JitterMs();

    // 20 stable ticks back at 20 ms -> must decay smoothly toward 0 (unlike old client bug stuck at 17.5 ms)
    for (int i = 0; i < 20; ++i) est.AddRttUs(20'000);
    EXPECT_LT(est.JitterMs(), peak * 0.25);
    EXPECT_LT(est.JitterMs(), 1.5);
    EXPECT_DOUBLE_EQ(est.LastRttMs(), 20.0);
}

TEST(R51NetworkMetrics, TransitJitterIsClockOffsetInvariantAndIgnoresIdleGaps) {
    net::TransitJitterEstimator est(500'000);
    constexpr std::int64_t kClockOffsetUs = 45'123'456;  // +45.1s unsynchronized peer clock
    constexpr std::int64_t kFrameUs = 16'666;
    constexpr std::int64_t kNetworkTransitUs = 12'000;

    // 30 perfectly paced frames with constant transit time and huge clock offset -> 0 jitter
    for (int i = 0; i < 30; ++i) {
        const std::int64_t sendUs = 1'000'000 + i * kFrameUs;
        const std::int64_t recvUs = sendUs + kClockOffsetUs + kNetworkTransitUs;
        est.AddPacket(sendUs, recvUs);
    }
    EXPECT_NEAR(est.JitterMs(), 0.0, 0.001);

    // 2-second static scene / pause gap -> must re-anchor without spiking jitter
    const std::int64_t afterPauseSend = 3'500'000;
    est.AddPacket(afterPauseSend, afterPauseSend + kClockOffsetUs + kNetworkTransitUs);
    EXPECT_NEAR(est.JitterMs(), 0.0, 0.001);

    // Inject real +/- 8 ms network transit variation (alternating +8ms / 0ms)
    for (int i = 1; i <= 40; ++i) {
        const std::int64_t sendUs = afterPauseSend + i * kFrameUs;
        const std::int64_t extraUs = (i % 2 == 0) ? 8'000 : 0;
        const std::int64_t recvUs = sendUs + kClockOffsetUs + kNetworkTransitUs + extraUs;
        est.AddPacket(sendUs, recvUs);
    }
    EXPECT_GT(est.JitterMs(), 5.0);
    EXPECT_LT(est.JitterMs(), 10.0);
}

TEST(R51VideoQueue, FreshKeyframeReplacesFullStaleQueueWithoutWastingIdr) {
    net::CodecAwareVideoQueue<int> q(/*capacity=*/3, /*maxAgeUs=*/120'000, /*cooldownUs=*/300'000);

    // Fill queue with 3 P-frames aged ~180 ms
    EXPECT_TRUE(q.Offer(1, false, 1'000'000).admitted);
    EXPECT_TRUE(q.Offer(2, false, 1'016'000).admitted);
    EXPECT_TRUE(q.Offer(3, false, 1'032'000).admitted);

    // Fresh IDR arrives while queue is full -> evicts stale P-frames and admits IDR immediately
    const auto res = q.Offer(4, /*keyframe=*/true, 1'200'000);
    EXPECT_TRUE(res.admitted);
    EXPECT_FALSE(res.requestKeyframe);
    EXPECT_EQ(res.droppedSupersededByKeyframe, 3u);

    net::VideoQueuePopResult popMeta;
    auto popped = q.TryPopFresh(1'201'000, popMeta);
    ASSERT_TRUE(popped.has_value());
    EXPECT_EQ(popped->payload, 4);
    EXPECT_TRUE(popped->keyframe);
    EXPECT_FALSE(popMeta.requestKeyframe);

    // Following P-frame is admitted cleanly because gate stayed synchronized
    EXPECT_TRUE(q.Offer(5, false, 1'217'000).admitted);
}

TEST(R51VideoQueue, StalePFrameEvictionBreaksGateAndNeverLeaksDependentPFrames) {
    net::CodecAwareVideoQueue<int> q(/*capacity=*/3, /*maxAgeUs=*/100'000, /*cooldownUs=*/300'000);

    EXPECT_TRUE(q.Offer(10, false, 1'000'000).admitted);
    EXPECT_TRUE(q.Offer(11, false, 1'016'000).admitted);

    // Pop at t = 1'200'000 (age 200ms > 100ms): must NOT transmit stale P-frames
    net::VideoQueuePopResult meta;
    auto popped = q.TryPopFresh(1'200'000, meta);
    EXPECT_FALSE(popped.has_value());
    EXPECT_EQ(meta.droppedStale, 2u);
    EXPECT_TRUE(meta.requestKeyframe);

    // Gate is now broken: dependent P-frames must be discarded, and keyframe requests
    // within the 300ms cooldown must be suppressed (no IDR storm).
    const auto p1 = q.Offer(12, false, 1'216'000);
    EXPECT_FALSE(p1.admitted);
    EXPECT_EQ(p1.discardedAwaitKey, 1u);
    EXPECT_FALSE(p1.requestKeyframe);

    const auto p2 = q.Offer(13, false, 1'232'000);
    EXPECT_FALSE(p2.admitted);
    EXPECT_FALSE(p2.requestKeyframe);

    // After cooldown expires (t = 1'510'000), another P-frame may re-trigger a keyframe request
    const auto p3 = q.Offer(14, false, 1'510'000);
    EXPECT_FALSE(p3.admitted);
    EXPECT_TRUE(p3.requestKeyframe);

    // Fresh IDR restores synchronization immediately
    const auto idr = q.Offer(15, true, 1'520'000);
    EXPECT_TRUE(idr.admitted);
    EXPECT_FALSE(idr.requestKeyframe);
    const auto stats = q.Stats(1'521'000);
    EXPECT_FALSE(stats.gateBroken);
    EXPECT_EQ(stats.droppedStale, 2u);
    EXPECT_GE(stats.keyframeRequestsSuppressed, 2u);
}

TEST(R51VideoQueue, StaleFrontJumpsDirectlyToQueuedFreshKeyframe) {
    net::CodecAwareVideoQueue<int> q(/*capacity=*/3, /*maxAgeUs=*/100'000, /*cooldownUs=*/300'000);
    EXPECT_TRUE(q.Offer(1, false, 1'000'000).admitted);
    EXPECT_TRUE(q.Offer(2, true, 1'080'000).admitted);  // queued before front became stale

    // At t = 1'120'000: frame 1 is 120ms old (stale), frame 2 is 40ms old (fresh IDR).
    // Must drop frame 1 and return frame 2 directly without breaking the gate!
    net::VideoQueuePopResult meta;
    auto popped = q.TryPopFresh(1'120'000, meta);
    ASSERT_TRUE(popped.has_value());
    EXPECT_EQ(popped->payload, 2);
    EXPECT_TRUE(popped->keyframe);
    EXPECT_EQ(meta.droppedStale, 1u);
    EXPECT_FALSE(meta.requestKeyframe);
    EXPECT_FALSE(q.Stats(1'120'000).gateBroken);
}

TEST(R51AdaptiveBitrate, AntiOscillationBackoffAndPostDowngradeCooldown) {
    net::AbrConfig cfg;
    cfg.enabled = true;
    cfg.minBitrateKbps = 2500;
    cfg.maxBitrateKbps = 15000;
    cfg.startupFraction = 0.75;  // 11250
    cfg.downgradeConfirmTicks = 2;
    cfg.recoveryHoldTicks = 6;
    cfg.postDowngradeCooldownTicks = 2;
    cfg.maxRecoveryHoldTicks = 24;

    net::AdaptiveBitrateController abr(cfg);

    // Verify post-downgrade cooldown prevents double-penalizing a single 2-tick drop burst
    net::AbrSample dropBurst{};
    dropBurst.rttMs = 70.0;
    dropBurst.droppedQueueFullDelta = 1;
    const auto d1 = abr.Tick(dropBurst);
    EXPECT_TRUE(d1.changed);
    EXPECT_EQ(d1.currentBitrateKbps, 9000u);
    const auto d2 = abr.Tick(dropBurst);
    EXPECT_FALSE(d2.changed);  // held by cooldown instead of immediately slashing to 7200

    // Now run the 60-tick 8000 kbps ceiling scenario and verify bounded oscillation
    abr.Configure(cfg);
    int changes = 0, downgrades = 0, upgrades = 0;
    for (int t = 0; t < 60; ++t) {
        const auto cur = abr.CurrentBitrateKbps();
        net::AbrSample s{};
        if (cur > 8000) {
            s.rttMs = 75.0;
            s.jitterMs = 28.0;
            s.sendLatencyMs = 24.0;
            s.sendQueueDepth = 2;
            s.oldestQueuedFrameAgeMs = 65.0;
            s.droppedQueueFullDelta = (cur > 9000) ? 1 : 0;
        } else {
            s.rttMs = 18.0;
            s.jitterMs = 1.5;
            s.sendLatencyMs = 2.0;
            s.sendQueueDepth = 0;
            s.oldestQueuedFrameAgeMs = 3.0;
        }
        const auto prev = cur;
        const auto d = abr.Tick(s);
        if (d.changed) {
            ++changes;
            if (d.currentBitrateKbps < prev) ++downgrades;
            else ++upgrades;
        }
    }
    // Baseline had 13 changes (5 downgrades, 8 upgrades); backoff must substantially reduce churn
    EXPECT_LE(changes, 8);
    EXPECT_LE(downgrades, 3);
    EXPECT_GE(abr.CurrentBitrateKbps(), 6000u);
    EXPECT_LE(abr.CurrentBitrateKbps(), 8500u);
}

TEST(R51AdaptiveBitrate, ProactiveQueueAgeTriggersBackpressureBeforeDrops) {
    net::AbrConfig cfg;
    cfg.enabled = true;
    cfg.minBitrateKbps = 2500;
    cfg.maxBitrateKbps = 15000;
    cfg.startupFraction = 1.0;
    cfg.downgradeConfirmTicks = 2;
    net::AdaptiveBitrateController abr(cfg);

    net::AbrSample aging{};
    aging.rttMs = 20.0;
    aging.jitterMs = 1.0;
    aging.sendLatencyMs = 5.0;
    aging.sendQueueDepth = 1;
    aging.oldestQueuedFrameAgeMs = 60.0;  // > 45 ms threshold, 0 drops
    EXPECT_FALSE(abr.Tick(aging).changed);
    const auto d = abr.Tick(aging);
    EXPECT_TRUE(d.changed);
    EXPECT_EQ(d.reason, net::AbrReason::QueueBackpressure);
    EXPECT_LT(d.currentBitrateKbps, 15000u);
}

TEST(R51Diagnostics, SeparatesNetworkJitterAppQueueAndFramePacing) {
    FramePacer pacer(60, FramePacingMode::Balanced);
    // Present 20 frames with ~16.666 ms cadence and one 24 ms hiccup
    std::int64_t t = 1'000'000;
    pacer.OnPresented(t);
    for (int i = 1; i <= 20; ++i) {
        t += (i == 10) ? 24'000 : 16'666;
        pacer.OnPresented(t);
    }
    const auto pct = pacer.FrameIntervalPercentiles();
    EXPECT_NEAR(pct.p50Ms, 16.666, 0.2);
    EXPECT_GT(pct.p99Ms, 20.0);
    EXPECT_GT(pacer.PacingJitterMs(), 0.0);
    EXPECT_LT(pacer.PacingJitterMs(), 2.0);

    client::ShellModel m;
    m.metrics.valid = true;
    m.metrics.recvFps = 60.0;
    m.metrics.decodedFps = 60.0;
    m.metrics.renderFps = 60.0;
    m.metrics.rttMs = 22.4;
    m.metrics.netRttJitterMs = 1.3;
    m.metrics.netTransitJitterMs = 2.1;
    m.metrics.appQueueMs = 0.85;
    m.metrics.pacingP50Ms = pct.p50Ms;
    m.metrics.pacingP95Ms = pct.p95Ms;
    m.metrics.pacingP99Ms = pct.p99Ms;
    m.metrics.pacingJitterMs = pacer.PacingJitterMs();

    const std::wstring text = client::ClientShell::BuildDiagnosticsText(m, PresentationMode::NativeFit);
    EXPECT_NE(text.find(L"netJitter(rtt 1.3 ms, transit 2.1 ms)"), std::wstring::npos);
    EXPECT_NE(text.find(L"appQueue 0.85 ms"), std::wstring::npos);
    EXPECT_NE(text.find(L"pacing(p50 "), std::wstring::npos);
}

TEST(R51Integration, StreamServerCodecAwareQueueAndRttJitterOverLoopbackTls) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());

    auto id = security::TlsIdentity::CreateSelfSigned();
    ASSERT_TRUE(id.has_value());
    const auto fp = (*id)->FingerprintBytes();

    auto codeRes = security::SessionCode::Generate();
    ASSERT_TRUE(codeRes.has_value());
    const auto code = *codeRes;

    HostConfig cfg;
    cfg.bindAddress = "127.0.0.1";
    cfg.port = 47961;
    cfg.useTls = true;
    cfg.allowLan = false;
    cfg.requireConsentPrompt = false;

    std::atomic<int> keyframeReqs{0};
    host::StreamServerCallbacks cb;
    cb.onKeyframeRequested = [&] { ++keyframeReqs; };

    host::StreamServer server(cfg, code, cb);
    server.SetTlsIdentity(*id);
    net::StreamConfigMsg sc;
    sc.codec = 1;
    sc.width = 1280;
    sc.height = 720;
    sc.fps = 60;
    sc.bitrateKbps = 8000;
    server.SetStreamConfig(sc);
    ASSERT_TRUE(server.Start().has_value());

    // Connect authenticated TLS client over loopback
    auto rawSock = net::TcpSocket::Connect("127.0.0.1", cfg.port, 3000, false);
    ASSERT_TRUE(rawSock.has_value());
    auto tlsCli = security::TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*rawSock)), fp, 5000);
    ASSERT_TRUE(tlsCli.has_value());
    net::MessageChannel ch(std::move(*tlsCli));
    auto hs = net::RunClientHandshake(ch, code, "r51-test-client", 5000, 5000);
    ASSERT_TRUE(hs.has_value());

    // Wait briefly for server to enter Streaming state
    for (int i = 0; i < 40 && server.Stats().state != host::SessionState::Streaming; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    ASSERT_EQ(server.Stats().state, host::SessionState::Streaming);

    // Send a synthetic IDR + 2 P-frames and receive them, answering any Ping to exercise RttJitterEstimator
    for (std::uint64_t n = 1; n <= 3; ++n) {
        encoder::EncodedFrame ef;
        ef.frameNumber = n;
        ef.captureUs = NowUs();
        ef.keyframe = (n == 1);
        ef.data = {0x00, 0x00, 0x00, 0x01, static_cast<std::uint8_t>(n == 1 ? 0x65 : 0x41), 0xAA, 0xBB};
        server.OfferFrame(std::move(ef));
    }

    int videoReceived = 0;
    const auto deadline = NowUs() + 2'000'000;
    while (videoReceived < 3 && NowUs() < deadline) {
        auto msg = ch.Receive(100);
        ASSERT_TRUE(msg.has_value());
        if (!*msg) continue;
        if ((*msg)->header.type == net::MessageType::Ping) {
            ASSERT_TRUE(ch.Send(net::MessageType::Pong, (*msg)->payload).has_value());
        } else if ((*msg)->header.type == net::MessageType::VideoFrame) {
            ++videoReceived;
        }
    }
    EXPECT_EQ(videoReceived, 3);
    for (int i = 0; i < 20 && server.Stats().framesSent < 3u; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    const auto stats = server.Stats();
    EXPECT_GE(stats.framesSent, 3u);
    EXPECT_EQ(stats.framesDroppedStale, 0u);
    EXPECT_GE(stats.networkJitterMs, 0.0);
    EXPECT_GE(stats.avgQueueWaitMs, 0.0);

    ch.Shutdown();
    server.Stop();
}

}  // namespace
}  // namespace orbit
