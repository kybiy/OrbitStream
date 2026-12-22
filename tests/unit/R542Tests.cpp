#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <thread>
#include <vector>

#include "audio/AudioPlayback.h"
#include "audio/OpusCodec.h"
#include "client/ClientStats.h"
#include "core/Clock.h"
#include "core/Version.h"
#include "host/FrameCadence.h"
#include "host/StreamServer.h"
#include "network/Handshake.h"
#include "network/UdpRecovery.h"
#include "security/Tls.h"

namespace orbit {
namespace {

TEST(R542Cadence, HighRefreshRatesHitTrue60FpsWithout55FpsLock) {
    struct Case {
        double refreshHz;
        double maxP95Ms;
    };
    const Case cases[] = {
        {60.0, 17.5},
        {120.0, 17.5},
        {144.0, 21.5},
        {165.0, 19.5},
        {220.0, 19.0},
        {240.0, 17.5},
    };

    for (const auto& c : cases) {
        host::FrameCadence cadence(/*intervalUs=*/16'667, host::CadenceMode::PhaseLocked);
        const std::int64_t t0 = 1'000'000;
        cadence.Reset(t0);
        const double stepUs = 1'000'000.0 / c.refreshHz;
        const std::int64_t durationUs = 10'000'000;  // 10 seconds
        std::vector<double> intervalsMs;
        std::int64_t lastEncUs = 0;

        for (std::int64_t tick = 0;; ++tick) {
            const std::int64_t nowUs = t0 + static_cast<std::int64_t>(std::llround(tick * stepUs));
            if (nowUs - t0 > durationUs) break;
            cadence.OnNewImage(nowUs);
            const auto d = cadence.Decide(nowUs, /*pending=*/true, /*allowRepeat=*/false);
            if (d.encode) {
                cadence.OnEncoded(nowUs, /*fresh=*/true, nowUs);
                if (lastEncUs > 0) {
                    const double dtMs = static_cast<double>(nowUs - lastEncUs) / 1000.0;
                    intervalsMs.push_back(dtMs);
                    // No back-to-back bursts (must be >= 10 ms between encoded frames at 60 FPS target)
                    EXPECT_GE(dtMs, 10.0) << "refreshHz=" << c.refreshHz;
                }
                lastEncUs = nowUs;
            }
        }

        ASSERT_GT(intervalsMs.size(), 500u) << "refreshHz=" << c.refreshHz;
        const double avgFps = static_cast<double>(intervalsMs.size()) / (static_cast<double>(durationUs) / 1e6);
        EXPECT_NEAR(avgFps, 60.0, 0.4) << "refreshHz=" << c.refreshHz;

        std::sort(intervalsMs.begin(), intervalsMs.end());
        const double p95 = intervalsMs[static_cast<std::size_t>(intervalsMs.size() * 0.95)];
        EXPECT_LE(p95, c.maxP95Ms) << "refreshHz=" << c.refreshHz;

        if (c.refreshHz == 220.0) {
            // Must actually use both 3-refresh (~13.64 ms) and 4-refresh (~18.18 ms) intervals (not locked to 55 FPS)
            const bool hasThreeRefresh = std::any_of(intervalsMs.begin(), intervalsMs.end(),
                                                     [](double v) { return v >= 13.0 && v <= 14.5; });
            const bool hasFourRefresh = std::any_of(intervalsMs.begin(), intervalsMs.end(),
                                                    [](double v) { return v >= 17.5 && v <= 19.0; });
            EXPECT_TRUE(hasThreeRefresh);
            EXPECT_TRUE(hasFourRefresh);
        }
    }
}

TEST(R542UdpWatchdog, NoFalseStallAfterGameLaunchLoadingPauseOrModeSwitch) {
    // Reproduces the exact host.log timeline (16:27:31.883 -> 16:27:35.393):
    // UDP activates at t=0, game takes 2.87 s to start emitting frames, then 35 frames arrive in 640 ms.
    net::udp::VideoLivenessWatchdog wd({3'500'000, 20, 1'000'000});
    const std::int64_t t0 = 10'000'000;
    wd.Arm(t0);

    // 2.87 seconds waiting for game launch (0 frames sent)
    EXPECT_FALSE(wd.Stalled(t0 + 2'870'000));

    // Game starts emitting 35 frames over 640 ms (before first 1 Hz ClientStats arrives)
    for (int i = 0; i < 35; ++i) {
        const std::int64_t t = t0 + 2'870'000 + i * 18'000;
        wd.OnExpected(t, 1);
        EXPECT_FALSE(wd.Stalled(t)) << "false stall during game launch ramp at frame " << i;
    }

    // ClientStats reports progress at t + 3.6 s
    wd.OnProgress(t0 + 3'600'000);

    // Mid-session loading screen / static menu / viewport switch pause for 4.0 seconds (0 frames)
    const std::int64_t resumeT = t0 + 7'600'000;
    EXPECT_FALSE(wd.Stalled(resumeT));

    // Video resumes for 1.0 second (60 frames) -> MUST NOT false-trigger
    for (int i = 0; i < 60; ++i) {
        const std::int64_t t = resumeT + i * 16'667;
        wd.OnExpected(t, 1);
        EXPECT_FALSE(wd.Stalled(t)) << "false stall right after loading pause at frame " << i;
    }

    // Genuine continuous 3.6 s video blackhole (0 progress while continuously emitting) -> MUST trigger
    std::int64_t tBlackhole = resumeT + 1'000'000;
    for (int i = 0; i < 160; ++i) {
        tBlackhole += 16'667;
        wd.OnExpected(tBlackhole, 1);
    }
    EXPECT_TRUE(wd.Stalled(tBlackhole));
}

TEST(R542TcpStability, SurvivesTransientCongestionAndReportsBuildLabel) {
    EXPECT_EQ(kBuildLabel.substr(0, 1), "R");  // exact label: R70Version.BuildLabel

    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());

    auto id = security::TlsIdentity::CreateSelfSigned();
    ASSERT_TRUE(id.has_value());
    const auto fp = (*id)->FingerprintBytes();
    const auto code = *security::SessionCode::Generate();

    HostConfig cfg;
    cfg.bindAddress = "127.0.0.1";
    cfg.port = 47982;
    cfg.useTls = true;
    cfg.allowLan = false;
    cfg.requireConsentPrompt = false;

    host::StreamServer server(cfg, code, {});
    server.SetTlsIdentity(*id);
    net::StreamConfigMsg sc;
    sc.codec = 1;
    sc.width = 1280;
    sc.height = 720;
    sc.fps = 60;
    sc.bitrateKbps = 8000;
    server.SetStreamConfig(sc);
    ASSERT_TRUE(server.Start().has_value());

    auto raw = net::TcpSocket::Connect("127.0.0.1", cfg.port, 3000, false);
    ASSERT_TRUE(raw.has_value());
    auto tls = security::TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)), fp, 5000);
    ASSERT_TRUE(tls.has_value());
    net::MessageChannel ch(std::move(*tls));
    ASSERT_TRUE(net::RunClientHandshake(ch, code, "r542-tcp-client", 5000, 5000).has_value());

    for (int i = 0; i < 40 && server.Stats().state != host::SessionState::Streaming; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_EQ(server.Stats().state, host::SessionState::Streaming);

    // Simulate a 450 ms transient congestion stall (no client reads/writes for 450 ms while Host offers frames)
    for (std::uint64_t n = 1; n <= 3; ++n) {
        encoder::EncodedFrame ef;
        ef.frameNumber = n;
        ef.captureUs = NowUs();
        ef.keyframe = (n == 1);
        ef.data.assign(4096, static_cast<std::uint8_t>(n));
        server.OfferFrame(std::move(ef));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    // Session MUST still be alive and streaming (no spurious disconnect)
    EXPECT_EQ(server.Stats().state, host::SessionState::Streaming);

    // Offer a fresh IDR after the stall and drain on Client -> session stays healthy
    {
        encoder::EncodedFrame ef;
        ef.frameNumber = 4;
        ef.captureUs = NowUs();
        ef.keyframe = true;
        ef.data.assign(4096, 0x55);
        server.OfferFrame(std::move(ef));
    }

    // Resume draining and answer Ping -> session stays healthy
    int receivedVideo = 0;
    const auto deadline = NowUs() + 2'000'000;
    while (receivedVideo < 1 && NowUs() < deadline) {
        auto m = ch.Receive(100);
        ASSERT_TRUE(m.has_value());
        if (!*m) continue;
        if ((*m)->header.type == net::MessageType::Ping) {
            ASSERT_TRUE(ch.Send(net::MessageType::Pong, (*m)->payload).has_value());
        } else if ((*m)->header.type == net::MessageType::VideoFrame) {
            ++receivedVideo;
        }
    }
    EXPECT_GE(receivedVideo, 1);
    EXPECT_EQ(server.Stats().state, host::SessionState::Streaming);

    ch.Shutdown();
    server.Stop();
}

TEST(R542SessionReset, CountersZeroCleanlyAcrossNewSessionsAndAudioReset) {
    // 1. ClientMeters::ResetSession()
    client::ClientMeters cm;
    cm.droppedQueue = 35;
    cm.droppedDecodeError = 4;
    cm.keyframeRequests = 33;
    cm.framesRendered = 9000;
    cm.rttUs = 250'000;
    cm.rttJitterUs = 44'000;
    cm.transitJitterUs = 9'000;
    cm.ResetSession();
    EXPECT_EQ(cm.droppedQueue.load(), 0u);
    EXPECT_EQ(cm.droppedDecodeError.load(), 0u);
    EXPECT_EQ(cm.keyframeRequests.load(), 0u);
    EXPECT_EQ(cm.framesRendered.load(), 0u);
    EXPECT_EQ(cm.rttUs.load(), 0);
    EXPECT_EQ(cm.rttJitterUs.load(), 0);
    EXPECT_EQ(cm.transitJitterUs.load(), 0);

    // 2. AudioJitterBuffer::ResetSessionStats() zeroes all session totals cleanly
    audio::AudioJitterBuffer buf(/*maxFrames=*/10, /*initialPrebuffer=*/3, /*maxAdaptivePrebuffer=*/5);
    const std::vector<float> pkt(audio::kOpusFrameSamplesPerChannel * audio::kOpusChannels, 0.25f);
    std::vector<float> out;
    std::int64_t t = 1'000'000;
    for (int i = 0; i < 3; ++i) buf.Push(pkt, t += 20'000);
    ASSERT_TRUE(buf.Pop(out, t));
    ASSERT_TRUE(buf.Pop(out, t));
    ASSERT_TRUE(buf.Pop(out, t));
    EXPECT_FALSE(buf.Pop(out, t + 5'000));
    buf.Push(pkt, t += 30'000);
    EXPECT_EQ(buf.Underruns(), 1u);
    EXPECT_EQ(buf.PrebufferWaits(), 1u);

    buf.ResetSessionStats();
    EXPECT_EQ(buf.Underruns(), 0u);
    EXPECT_EQ(buf.Drops(), 0u);
    EXPECT_EQ(buf.SourceGaps(), 0u);
    EXPECT_EQ(buf.PrebufferWaits(), 0u);
    EXPECT_EQ(buf.DriftAdjustments(), 0u);
    EXPECT_DOUBLE_EQ(buf.TrimmedMs(), 0.0);
    EXPECT_EQ(buf.QueuedPackets(), 0u);

    // 3. StreamServer resets per-session counters across reconnects
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    auto id = security::TlsIdentity::CreateSelfSigned();
    ASSERT_TRUE(id.has_value());
    const auto fp = (*id)->FingerprintBytes();
    const auto code = *security::SessionCode::Generate();

    HostConfig cfg;
    cfg.bindAddress = "127.0.0.1";
    cfg.port = 47983;
    cfg.useTls = true;
    cfg.allowLan = false;
    cfg.requireConsentPrompt = false;
    host::StreamServer server(cfg, code, {});
    server.SetTlsIdentity(*id);
    net::StreamConfigMsg sc;
    sc.codec = 1; sc.width = 1280; sc.height = 720; sc.fps = 60; sc.bitrateKbps = 8000;
    server.SetStreamConfig(sc);
    ASSERT_TRUE(server.Start().has_value());

    // Session 1: send KeyframeRequest so counter > 0
    {
        auto raw = net::TcpSocket::Connect("127.0.0.1", cfg.port, 3000, false);
        ASSERT_TRUE(raw.has_value());
        auto tls = security::TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)), fp, 5000);
        ASSERT_TRUE(tls.has_value());
        net::MessageChannel ch(std::move(*tls));
        ASSERT_TRUE(net::RunClientHandshake(ch, code, "r542-s1", 5000, 5000).has_value());
        for (int i = 0; i < 40 && server.Stats().state != host::SessionState::Streaming; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ASSERT_TRUE(ch.Send(net::MessageType::KeyframeRequest, net::EncodeU8(2)).has_value());
        for (int i = 0; i < 40 && server.Stats().keyframeRequests == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_GE(server.Stats().keyframeRequests, 1u);
        ch.Shutdown();
        for (int i = 0; i < 60 && server.Stats().state != host::SessionState::Listening; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    }

    // Session 2: counters MUST start cleanly at 0
    {
        auto raw = net::TcpSocket::Connect("127.0.0.1", cfg.port, 3000, false);
        ASSERT_TRUE(raw.has_value());
        auto tls = security::TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)), fp, 5000);
        ASSERT_TRUE(tls.has_value());
        net::MessageChannel ch(std::move(*tls));
        ASSERT_TRUE(net::RunClientHandshake(ch, code, "r542-s2", 5000, 5000).has_value());
        for (int i = 0; i < 40 && server.Stats().state != host::SessionState::Streaming; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const auto s2 = server.Stats();
        EXPECT_EQ(s2.keyframeRequests, 0u);
        EXPECT_EQ(s2.framesSent, 0u);
        EXPECT_EQ(s2.udpFallbacks, 0u);
        EXPECT_EQ(s2.lastFallbackReason, net::UdpFallbackReason::None);
        ch.Shutdown();
    }
    server.Stop();
}

}  // namespace
}  // namespace orbit
