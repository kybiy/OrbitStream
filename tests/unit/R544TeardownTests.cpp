// R5.4.4: Host & Client teardown with UDP-GCM active ("Desconectar e fechar jogo" hang, field 19/12 14:35:50Z).
// Loopback TLS control + UDP-GCM media (video + audio + FEC + NACK + pacer) through the real StreamServer and the
// real GameSessionCoordinator control loop. The game itself is replaced by a test session runner that streams
// frames and, when stopped, waits 150-300 ms like a game that has to be closed / terminated.
#include "LoopbackHarness.h"

#include "core/Version.h"

namespace orbit {

using namespace std::chrono_literals;
using namespace orbit::testing;

// (a) the field scenario: UDP-GCM streaming with FEC + NACK + pacer, then "Desconectar e fechar jogo" with a
// delayed game termination. Everything must end: completed log line, session ended, threads joined, Idle.
TEST(R544Teardown, CloseAndDisconnectWithUdpGcmStreamingCompletesCleanly) {
    DataDirSandbox sandbox("a");
    const auto logPath = sandbox.dir / "logs" / "host.log";
    log::Configure(log::Level::Info, logPath, false);
    struct LogRestore {
        ~LogRestore() { log::Configure(log::Level::Warn); }
    } logRestore;
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    std::uint64_t nackReceived = 0, paritySent = 0, completions = 0;
    double closeMs = 0;
    bool listening = false, gotDisconnect = false;
    int gamesClosed = 0;
    {
        CoordHost h(47944);
        h.closeDelay = 250ms;
        ASSERT_TRUE(h.server->Start().has_value());
        Peer c;
        StartStreaming(h, c, "r544-close-udp");
        if (HasFatalFailure()) return;
        c.udpc->TestImpairment().lossPerMille = 15;  // 1.5 % loss: FEC parity + NACK retransmissions in flight
        std::this_thread::sleep_for(700ms);
        const auto before = h.server->Stats();
        nackReceived = before.udp.nackReceived;
        paritySent = before.udp.paritySent;
        const std::int64_t t0 = NowUs();
        ASSERT_TRUE(c.CloseGameAndDisconnect());
        gotDisconnect = WaitFor([&] { return c.gotDisconnect.load(); }, 5000);
        closeMs = (NowUs() - t0) / 1000.0;
        listening = BackToListening(h);
        completions = h.coord->CloseAndDisconnectCompletions();
        gamesClosed = h.gamesClosed.load();
        const auto st0 = NowUs();
        c.Close(false);
        EXPECT_LT(NowUs() - st0, 1'000'000) << "client UDP + TLS teardown must not block";
    }
    log::Configure(log::Level::Warn);
    const std::string text = ReadFile(logPath);
    std::printf("[R544-a] close-and-disconnect over UDP-GCM: client saw Disconnect after %.0f ms, nack received %llu, parity %llu\n",
                closeMs, static_cast<unsigned long long>(nackReceived), static_cast<unsigned long long>(paritySent));
    EXPECT_TRUE(gotDisconnect);
    EXPECT_TRUE(listening);
    EXPECT_EQ(completions, 1u);
    EXPECT_EQ(gamesClosed, 1);
    EXPECT_GT(paritySent, 0u);
    EXPECT_NE(text.find("close-and-disconnect authorized"), std::string::npos);
    EXPECT_NE(text.find("close-and-disconnect completed"), std::string::npos);
    EXPECT_NE(text.find("session ended: reason=4"), std::string::npos);  // KickedByHost after completion
    EXPECT_EQ(text.find("still waiting for the session worker"), std::string::npos);
    EXPECT_EQ(text.find("slow session teardown"), std::string::npos);
    EXPECT_LT(text.find("close-and-disconnect completed"), text.find("session ended: reason=4"));
}

// (b) >= 10 cycles connect -> UDP burst -> close-and-disconnect / plain disconnect -> reconnect, one host.
TEST(R544Teardown, TenReconnectCyclesAlternatingCloseAndDisconnectAndPlainDisconnect) {
    DataDirSandbox sandbox("b");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47945);
    h.closeDelay = 150ms;
    ASSERT_TRUE(h.server->Start().has_value());
    constexpr int kCycles = 10;
    int closeCycles = 0;
    double worstMs = 0;
    for (int i = 0; i < kCycles; ++i) {
        SCOPED_TRACE(i);
        Peer c;
        StartStreaming(h, c, "r544-cycle-" + std::to_string(i), 10);
        if (HasFatalFailure()) return;
        std::this_thread::sleep_for(250ms);  // UDP burst
        const std::int64_t t0 = NowUs();
        if (i % 2 == 0) {
            ASSERT_TRUE(c.CloseGameAndDisconnect());
            ++closeCycles;
            EXPECT_TRUE(WaitFor([&] { return c.gotDisconnect.load(); }, 5000));
            c.Close(false);
        } else {
            c.Close(true);  // plain Disconnect from the client
        }
        EXPECT_TRUE(BackToListening(h));
        worstMs = std::max(worstMs, (NowUs() - t0) / 1000.0);
        EXPECT_EQ(h.coord->CloseAndDisconnectCompletions(), static_cast<std::uint64_t>(closeCycles));
    }
    std::printf("[R544-b] %d cycles (%d close-and-disconnect), worst teardown %.0f ms, sessions %d, games closed %d\n", kCycles,
                closeCycles, worstMs, h.sessionsStarted.load(), h.gamesClosed.load());
    EXPECT_EQ(h.sessionsStarted.load(), kCycles);
    EXPECT_EQ(h.gamesClosed.load(), kCycles);
    EXPECT_LT(worstMs, 5000.0);
}

// (c1) abrupt Host drop mid-burst while the client receives, NACKs and reassembles: the client sees the end of
// the session, its UDP client stops promptly, and it can connect again (ready state).
TEST(R544Teardown, AbruptHostDropMidBurstClientReturnsToReady) {
    DataDirSandbox sandbox("c1");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    double udpStopMs = 0;
    std::uint64_t nackRequested = 0;
    {
        auto h = std::make_unique<CoordHost>(47946);
        ASSERT_TRUE(h->server->Start().has_value());
        Peer c;
        StartStreaming(*h, c, "r544-host-drop");
        if (HasFatalFailure()) return;
        c.udpc->TestImpairment().lossPerMille = 30;
        std::this_thread::sleep_for(500ms);
        h->server->Stop();  // the host goes away while frames, parity, NACKs and audio are in flight
        EXPECT_TRUE(WaitFor([&] { return c.closed.load(); }, 3000));
        nackRequested = c.udpc->Stats().nackRequestedFragments;
        const std::int64_t t0 = NowUs();
        c.Close(false);
        udpStopMs = (NowUs() - t0) / 1000.0;
        h->Shutdown();
    }
    // ready again: a fresh host on the same port accepts the same client flow
    {
        CoordHost h2(47946);
        ASSERT_TRUE(h2.server->Start().has_value());
        Peer c2;
        StartStreaming(h2, c2, "r544-after-host-drop", 10);
        c2.Close(true);
        EXPECT_TRUE(BackToListening(h2));
    }
    std::printf("[R544-c1] host dropped mid-burst: client NACKed %llu fragments, client teardown %.0f ms\n",
                static_cast<unsigned long long>(nackRequested), udpStopMs);
    EXPECT_LT(udpStopMs, 1000.0);
}

// (c2) abrupt client drop mid-burst (no Disconnect, UDP client killed): the host session ends, the coordinator
// worker stops, and the next client is served.
TEST(R544Teardown, AbruptClientDropMidBurstHostRecoversAndServesNextClient) {
    DataDirSandbox sandbox("c2");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47947);
    ASSERT_TRUE(h.server->Start().has_value());
    {
        Peer c;
        StartStreaming(h, c, "r544-client-drop");
        if (HasFatalFailure()) return;
        c.udpc.reset();  // UDP receiver destroyed mid-burst (crash stand-in)
        c.ch->Shutdown();
        if (c.rx.joinable()) {
            c.rx.request_stop();
            c.rx.join();
        }
        EXPECT_TRUE(BackToListening(h, 5000));
    }
    Peer next;
    StartStreaming(h, next, "r544-next-client", 10);
    next.Close(true);
    EXPECT_TRUE(BackToListening(h));
    EXPECT_EQ(h.sessionsStarted.load(), 2);
    EXPECT_EQ(h.gamesClosed.load(), 2);
}

// (d) idempotent double Stop and concurrent Stop on UdpMediaServer and UdpMediaClient, with a pacer backlog
// spread over ~1.5 s and senders still running. Stop must be prompt, Send* must fail after it.
TEST(R544Teardown, UdpServerAndClientStopIsIdempotentAndConcurrentSafe) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        auto srv = udp::UdpMediaServer::Create("127.0.0.1", {});
        ASSERT_TRUE(srv.has_value());
        auto server = std::shared_ptr<udp::UdpMediaServer>(std::move(*srv));
        udp::PaceConfig slow;  // a deliberately slow pacer: an IDR takes ~1.5 s to leave
        slow.bitrateKbps = 100;
        slow.fps = 1;
        slow.minPaceKbps = 1;
        slow.rateMultiplier = 1.0;
        slow.headBurst = 1;
        slow.maxSpreadUs = 3'000'000;
        server->SetPacing(slow);
        auto offer = server->Offer();
        std::atomic<int> got{0};
        udp::UdpMediaClient::Callbacks cb;
        cb.onVideo = [&got](std::vector<std::uint8_t>, bool) { ++got; };
        auto cl = udp::UdpMediaClient::Create("127.0.0.1", offer, std::move(cb), {});
        security::SecureZero(offer.key.data(), offer.key.size());
        ASSERT_TRUE(cl.has_value());
        auto client = std::shared_ptr<udp::UdpMediaClient>(std::move(*cl));
        ASSERT_TRUE(client->Probe(1500).has_value());
        ASSERT_TRUE(WaitFor([&] { return server->PeerValidated(); }, 1000));
        const auto hdr = Bytes(24, 1);
        const auto idr = Bytes(80'000, 2);
        ASSERT_TRUE(server->SendVideo(hdr, idr, true).has_value());  // backlog for the pacer
        std::atomic<bool> go{false};
        std::atomic<int> sendsAfterStop{0};
        std::vector<std::jthread> senders;
        for (int s = 0; s < 2; ++s) {
            senders.emplace_back([&, s](std::stop_token st) {
                const auto p = Bytes(9'000, static_cast<std::uint8_t>(s));
                while (!st.stop_requested()) {
                    (void)server->SendVideo(hdr, p, false);
                    (void)server->SendAudio(hdr, std::span(p).first(200));
                    (void)client->SendPing(std::span(p).first(16));
                    std::this_thread::sleep_for(1ms);
                }
            });
        }
        std::this_thread::sleep_for(100ms);
        const std::int64_t t0 = NowUs();
        std::vector<std::jthread> stoppers;
        for (int k = 0; k < 8; ++k) {
            stoppers.emplace_back([&, k] {
                while (!go.load()) std::this_thread::yield();
                if (k % 2 == 0) server->Stop();
                else client->Stop();
            });
        }
        go = true;
        for (auto& t : stoppers) t.join();
        const double stopMs = (NowUs() - t0) / 1000.0;
        for (auto& t : senders) t.request_stop();
        senders.clear();
        server->Stop();  // double Stop: no-op
        client->Stop();
        if (!server->SendVideo(hdr, idr, false)) ++sendsAfterStop;
        if (!server->SendAudio(hdr, hdr)) ++sendsAfterStop;
        if (!client->SendPing(hdr)) ++sendsAfterStop;
        std::printf("[R544-d] round %d: 8 concurrent Stop() with a 1.5 s pacer backlog returned in %.1f ms\n", round, stopMs);
        EXPECT_LT(stopMs, 500.0);
        EXPECT_EQ(sendsAfterStop.load(), 3);
        (void)server->Stats();  // still readable after Stop (UI thread may read it)
        (void)client->Stats();
        server.reset();  // destructor after Stop: no second join, no terminate
        client.reset();
    }
}

TEST(R544Version, BuildLabel) { EXPECT_EQ(kBuildLabel.substr(0, 1), "R"); }  // exact label: R70Version.BuildLabel

}  // namespace orbit
