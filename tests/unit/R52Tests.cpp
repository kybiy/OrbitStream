#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio/AudioPlayback.h"
#include "audio/OpusCodec.h"
#include "client/ClientShell.h"
#include "core/Clock.h"
#include "core/FramePacer.h"
#include "host/GameSessionCoordinator.h"
#include "host/StreamServer.h"
#include "library/GameLibrary.h"
#include "network/Handshake.h"
#include "network/Protocol.h"
#include "network/SendScheduler.h"
#include "security/Tls.h"

namespace orbit {
namespace {

TEST(R52Audio, AdaptivePrebufferAbsorbsTailscaleBurstsAndRecovers) {
    audio::AudioJitterBuffer buf(/*maxFrames=*/10, /*initialPrebuffer=*/3, /*maxAdaptivePrebuffer=*/5);
    const std::vector<float> pkt(audio::kOpusFrameSamplesPerChannel * audio::kOpusChannels, 0.25f);
    std::vector<float> out;
    std::int64_t t = 1'000'000;

    EXPECT_EQ(buf.TargetPackets(), 3u);
    EXPECT_DOUBLE_EQ(buf.TargetBufferMs(), 60.0);

    // Requires 3 packets (60 ms) to start playing
    buf.Push(pkt, t);
    buf.Push(pkt, t += 20'000);
    EXPECT_FALSE(buf.Pop(out, t));
    buf.Push(pkt, t += 20'000);
    ASSERT_TRUE(buf.Pop(out, t));
    EXPECT_TRUE(buf.Playing());

    // Drain remaining 2 packets then starve once -> real underrun bumps target 3 -> 4 (80 ms)
    ASSERT_TRUE(buf.Pop(out, t));
    ASSERT_TRUE(buf.Pop(out, t));
    EXPECT_FALSE(buf.Pop(out, t + 5'000));
    buf.Push(pkt, t += 30'000);
    EXPECT_EQ(buf.Underruns(), 1u);
    EXPECT_EQ(buf.TargetPackets(), 4u);
    EXPECT_DOUBLE_EQ(buf.TargetBufferMs(), 80.0);

    // Fill 4 packets to resume, then sustain 255 healthy ticks -> target steps gently back down to 3
    for (int i = 0; i < 3; ++i) buf.Push(pkt, t += 20'000);
    ASSERT_TRUE(buf.Pop(out, t));
    for (int i = 0; i < 255; ++i) {
        buf.Push(pkt, t += 20'000);
        ASSERT_TRUE(buf.Pop(out, t));
    }
    EXPECT_EQ(buf.TargetPackets(), 3u);

    // Simulate Host clock slightly faster than Client (sustained high watermark > target + 3)
    for (int i = 0; i < 4; ++i) buf.Push(pkt, t += 20'000);
    for (int i = 0; i < 105; ++i) {
        buf.Push(pkt, t += 20'000);
        ASSERT_TRUE(buf.Pop(out, t));
    }
    EXPECT_GE(buf.DriftAdjustments(), 1u);
}

TEST(R52Audio, PacedWasapiDrainPreventsStartupUnderrunLoop) {
    // Same 10-second Tailscale jitter + 35 ms burst workload as baseline, with R5.2 adaptive buffer + 20 ms WASAPI cap.
    audio::AudioJitterBuffer buf(/*maxFrames=*/10, /*initialPrebuffer=*/3, /*maxAdaptivePrebuffer=*/5);
    const std::size_t pktFloats = audio::kOpusFrameSamplesPerChannel * audio::kOpusChannels;
    const std::size_t wasapiCapFloats = pktFloats * 2;     // 40 ms device buffer
    const std::size_t targetPadFloats = pktFloats;         // 20 ms target hardware padding
    std::size_t wasapiFillFloats = 0;
    std::vector<float> current;
    std::size_t currentPos = 0;

    auto jitterFor = [](int idx) -> std::int64_t {
        if (idx % 25 == 12) return 35'000;
        static constexpr std::int64_t kPat[7] = {0, 6'000, -4'000, 11'000, -8'000, 9'000, -3'000};
        return kPat[idx % 7];
    };
    std::vector<std::int64_t> arrivals;
    for (int i = 0; i < 500; ++i) arrivals.push_back(1'000'000 + static_cast<std::int64_t>(i) * 20'000 + jitterFor(i));
    std::sort(arrivals.begin(), arrivals.end());

    std::size_t nextPkt = 0;
    for (std::int64_t now = 1'000'000; now <= 11'200'000; now += 4'000) {
        const std::size_t hwConsume = 384;  // 4 ms @ 48kHz stereo
        wasapiFillFloats = wasapiFillFloats > hwConsume ? (wasapiFillFloats - hwConsume) : 0;
        while (nextPkt < arrivals.size() && arrivals[nextPkt] <= now) {
            buf.Push(std::vector<float>(pktFloats, 0.25f), arrivals[nextPkt]);
            ++nextPkt;
        }
        const std::size_t avail = wasapiCapFloats - wasapiFillFloats;
        const std::size_t desired = wasapiFillFloats < targetPadFloats ? (targetPadFloats - wasapiFillFloats) : 0;
        const std::size_t toWrite = std::min(avail, desired);
        std::size_t written = 0;
        while (written < toWrite) {
            if (currentPos >= current.size()) {
                if (!buf.Pop(current, now)) break;
                currentPos = 0;
            }
            const std::size_t n = std::min(toWrite - written, current.size() - currentPos);
            written += n;
            currentPos += n;
        }
        wasapiFillFloats += toWrite;
    }
    EXPECT_EQ(buf.Underruns(), 0u);
    EXPECT_EQ(buf.Drops(), 0u);
}

TEST(R52Scheduler, ControlAndAudioPreemptQueuedVideoPreservingH264Order) {
    net::PrioritySendScheduler<int, int> sched(/*videoCap=*/3, /*maxAgeUs=*/120'000, /*cooldown=*/300'000, /*audioCap=*/16,
                                               /*ctrlCap=*/64);

    // Queue 3 video frames (IDR=1, P=2, P=3) first
    EXPECT_TRUE(sched.OfferVideo(1, true, 1'000'000).admitted);
    EXPECT_TRUE(sched.OfferVideo(2, false, 1'016'000).admitted);
    EXPECT_TRUE(sched.OfferVideo(3, false, 1'032'000).admitted);

    // Now Audio (100) and Control (Ping) arrive behind the queued video frames
    EXPECT_TRUE(sched.OfferAudio(100));
    EXPECT_TRUE(sched.OfferControl(net::MessageType::Ping, {1, 2, 3, 4}, 1'033'000));

    net::VideoQueuePopResult staleMeta;
    // 1st pop MUST be Control (Ping)
    auto p1 = sched.TryPopNext(1'034'000, staleMeta);
    ASSERT_TRUE(p1.has_value());
    EXPECT_EQ(p1->priority, net::SendPriority::Control);
    EXPECT_EQ(p1->control->type, net::MessageType::Ping);

    // 2nd pop MUST be Audio (100)
    auto p2 = sched.TryPopNext(1'034'000, staleMeta);
    ASSERT_TRUE(p2.has_value());
    EXPECT_EQ(p2->priority, net::SendPriority::Audio);
    EXPECT_EQ(*p2->audio, 100);

    // 3rd, 4th, 5th pops MUST be Video in exact H.264 order: IDR(1), P(2), P(3)
    for (int expected : {1, 2, 3}) {
        auto pv = sched.TryPopNext(1'035'000, staleMeta);
        ASSERT_TRUE(pv.has_value());
        EXPECT_EQ(pv->priority, net::SendPriority::Video);
        EXPECT_EQ(pv->video->payload, expected);
    }
}

TEST(R52Pacing, BurstCatchupSkipsSleepAndReducesTailP99) {
    FramePacer pacer(60, FramePacingMode::Balanced);
    pacer.OnPresented(1'000'000);

    // Single frame arriving early (8ms after previous) requests a bounded wait
    const auto dSingle = pacer.Evaluate(1'008'000, /*decodedQueueDepth=*/1);
    EXPECT_FALSE(dSingle.presentNow);
    EXPECT_FALSE(dSingle.skipStaleDecoded);
    EXPECT_GT(dSingle.waitUs, 0);

    // Burst catch-up (2 frames received in one batch) must NOT sleep (skipStaleDecoded = true, waitUs = 0)
    const auto dBurst = pacer.Evaluate(1'008'000, /*decodedQueueDepth=*/2);
    EXPECT_TRUE(dBurst.skipStaleDecoded);
    EXPECT_EQ(dBurst.waitUs, 0);
}

TEST(R52CloseGame, ProtocolAndCoordinatorPolicyEnforcement) {
    // Wire protocol registration & SessionError round-trip (backward-compatible StopGameRequest mode)
    EXPECT_TRUE(net::IsKnownType(static_cast<std::uint8_t>(net::MessageType::StopGameRequest)));
    EXPECT_EQ(net::MaxPayloadFor(net::MessageType::StopGameRequest), net::kMaxControlPayload);
    EXPECT_EQ(net::kStopGameAndDisconnect, 1u);

    const net::SessionStatusMsg stMsg{net::GameSessionState::Playing, "game-1", "locked",
                                      net::SessionError::CloseRejectedByHostPolicy};
    const auto decoded = net::DecodeSessionStatus(net::Encode(stMsg));
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->error, net::SessionError::CloseRejectedByHostPolicy);

    // Coordinator policy enforcement: reject when Host remote-input lock is active or remote input disabled
    net::WinsockScope wsa;
    HostConfig cfg;
    cfg.port = 47972;
    cfg.useTls = false;
    cfg.allowRemoteInput = true;
    auto code = *security::SessionCode::Generate();
    host::StreamServer server(cfg, code, {});
    auto lib = std::make_shared<library::GameLibrary>();
    std::mutex libMutex;
    host::GameSessionCoordinator coord(cfg, server, lib, libMutex);

    // 1. Locked by Host -> MUST reject
    coord.SetHostInputLocked(true);
    EXPECT_FALSE(coord.RequestCloseGameAndDisconnect());

    // 2. Unlocked, but allowRemoteInput == false -> MUST reject
    coord.SetHostInputLocked(false);
    coord.SetAllowRemoteInput(false);
    EXPECT_FALSE(coord.RequestCloseGameAndDisconnect());

    // 3. Unlocked and allowRemoteInput == true -> authorized
    coord.SetAllowRemoteInput(true);
    EXPECT_TRUE(coord.RequestCloseGameAndDisconnect());

    coord.Shutdown();
}

TEST(R52Integration, DisconnectLeavesGameCallbackUntouchedWhileCloseAndDisconnectTriggersExplicitlyOverTls) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());

    auto id = security::TlsIdentity::CreateSelfSigned();
    ASSERT_TRUE(id.has_value());
    const auto fp = (*id)->FingerprintBytes();
    const auto code = *security::SessionCode::Generate();

    HostConfig cfg;
    cfg.bindAddress = "127.0.0.1";
    cfg.port = 47973;
    cfg.useTls = true;
    cfg.allowLan = false;
    cfg.requireConsentPrompt = false;

    std::atomic<int> closeAndDiscCalls{0};
    host::StreamServerCallbacks cb;
    cb.onCloseGameAndDisconnect = [&] { ++closeAndDiscCalls; };

    host::StreamServer server(cfg, code, cb);
    server.SetHostMode(host::HostMode::GameOnly);
    server.SetTlsIdentity(*id);
    net::StreamConfigMsg sc;
    sc.codec = 1;
    sc.width = 1280;
    sc.height = 720;
    sc.fps = 60;
    sc.bitrateKbps = 8000;
    server.SetStreamConfig(sc);
    ASSERT_TRUE(server.Start().has_value());

    // Session 1: involuntary disconnect (Shutdown without CloseGameAndDisconnectRequest) MUST NOT trigger close callback
    {
        auto raw = net::TcpSocket::Connect("127.0.0.1", cfg.port, 3000, false);
        ASSERT_TRUE(raw.has_value());
        auto tls = security::TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)), fp, 5000);
        ASSERT_TRUE(tls.has_value());
        net::MessageChannel ch(std::move(*tls));
        ASSERT_TRUE(net::RunClientHandshake(ch, code, "r52-drop-client", 5000, 5000).has_value());
        for (int i = 0; i < 40 && server.Stats().state != host::SessionState::Streaming; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ch.Shutdown();
        for (int i = 0; i < 60 && server.Stats().state != host::SessionState::Listening; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        EXPECT_EQ(closeAndDiscCalls.load(), 0);
    }

    // Session 2: plain Disconnect MUST NOT trigger close callback
    {
        auto raw = net::TcpSocket::Connect("127.0.0.1", cfg.port, 3000, false);
        ASSERT_TRUE(raw.has_value());
        auto tls = security::TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)), fp, 5000);
        ASSERT_TRUE(tls.has_value());
        net::MessageChannel ch(std::move(*tls));
        ASSERT_TRUE(net::RunClientHandshake(ch, code, "r52-plain-disc", 5000, 5000).has_value());
        for (int i = 0; i < 40 && server.Stats().state != host::SessionState::Streaming; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ASSERT_TRUE(ch.Send(net::MessageType::Disconnect, net::EncodeU8(5)).has_value());
        ch.Shutdown();
        for (int i = 0; i < 60 && server.Stats().state != host::SessionState::Listening; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        EXPECT_EQ(closeAndDiscCalls.load(), 0);
    }

    // Session 3: explicit authenticated CloseGameAndDisconnectRequest MUST invoke callback exactly once
    {
        auto raw = net::TcpSocket::Connect("127.0.0.1", cfg.port, 3000, false);
        ASSERT_TRUE(raw.has_value());
        auto tls = security::TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)), fp, 5000);
        ASSERT_TRUE(tls.has_value());
        net::MessageChannel ch(std::move(*tls));
        ASSERT_TRUE(net::RunClientHandshake(ch, code, "r52-close-client", 5000, 5000).has_value());
        for (int i = 0; i < 40 && server.Stats().state != host::SessionState::Streaming; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ASSERT_TRUE(ch.Send(net::MessageType::StopGameRequest, net::EncodeU8(net::kStopGameAndDisconnect)).has_value());
        for (int i = 0; i < 50 && closeAndDiscCalls.load() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_EQ(closeAndDiscCalls.load(), 1);
        ch.Shutdown();
    }

    server.Stop();
}

TEST(R52Diagnostics, ClientReportIncludesExtendedAudioMetrics) {
    client::ShellModel m;
    m.metrics.valid = true;
    m.metrics.audioBufferMs = 60.0;
    m.metrics.audioTargetMs = 80.0;
    m.metrics.audioUnderruns = 2;
    m.metrics.audioDrops = 1;
    m.metrics.audioSourceGaps = 3;
    m.metrics.audioDriftAdjustments = 4;

    const std::wstring text = client::ClientShell::BuildDiagnosticsText(m, PresentationMode::FillScreen);
    EXPECT_NE(text.find(L"audio(buf 60 ms / target 80 ms, underruns 2, drops 1, gaps 3, driftAdj 4)"), std::wstring::npos);
}

}  // namespace
}  // namespace orbit
