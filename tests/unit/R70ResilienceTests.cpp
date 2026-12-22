// R7.0 Stage 1: tolerant UDP watchdog, Host-driven UDP re-probe (TCP-TLS fallback -> UDP-GCM recovery)
// and the auto-reconnect policy, on TLS + UDP loopback.
#include "LoopbackHarness.h"

#include "client/ClientSettings.h"
#include "client/ReconnectPolicy.h"
#include "network/UdpResilience.h"

namespace orbit {
using namespace std::chrono_literals;
using namespace orbit::testing;

namespace {

// Process-wide UDP blackhole (both directions, survives the endpoints being recreated); always cleared.
struct Blackout {
    Blackout() { udp::TestBlackholeAll() = true; }
    ~Blackout() { udp::TestBlackholeAll() = false; }
};

// The real Client's UDP behaviour (src/client/main.cpp) on top of the harness Peer: kClientUdpSilenceUs
// watchdog -> Fallback(ClientRxTimeout); a new UdpOffer while on TCP-TLS -> authenticated probe -> Active,
// or Fallback(ProbeTimeout) when the probe fails. Every UDP video frame is checked byte by byte.
struct ResilientClient {
    Peer& p;
    std::mutex mu;
    std::unique_ptr<udp::UdpMediaClient> udpc;
    std::atomic<int> delivered{0}, corrupt{0}, fallbacks{0}, recoveries{0}, probeFailures{0}, hostFallbacks{0};
    std::atomic<bool> active{false};
    int offersSeen = 0;
    std::jthread worker;

    explicit ResilientClient(Peer& peer) : p(peer) {
        p.onOther = [this](const net::Message& m) {
            if (m.header.type != net::MessageType::UdpStatus) return;
            if (auto s = net::DecodeUdpStatus(m.payload); s && s->code == net::UdpStatusCode::Fallback) ++hostFallbacks;
        };
    }
    ~ResilientClient() { Stop(); }

    void CheckFrame(const std::vector<std::uint8_t>& payload) {
        auto hdr = net::DecodeVideoFrameHeader(payload);
        if (!hdr || payload.size() < net::VideoFrameHeaderMsg::kSize) {
            ++corrupt;
            return;
        }
        const std::span<const std::uint8_t> data(payload.data() + net::VideoFrameHeaderMsg::kSize, payload.size() - net::VideoFrameHeaderMsg::kSize);
        const auto expect = Bytes(hdr->keyframe ? 60'000 : 9'000, static_cast<std::uint8_t>(hdr->frameNumber));
        if (data.size() != expect.size() || !std::equal(data.begin(), data.end(), expect.begin())) ++corrupt;
        ++delivered;
    }

    // Probe the latest offer (first activation or a Host re-probe).
    bool Activate(bool reprobe) {
        std::optional<net::UdpOfferMsg> o;
        {
            std::lock_guard lock(p.mu);
            o = p.offer;
        }
        if (!o) return false;
        udp::UdpMediaClient::Callbacks cb;
        cb.onVideo = [this](std::vector<std::uint8_t> payload, bool) { CheckFrame(payload); };
        auto* c = p.ch.get();
        cb.onVideoLoss = [c] {
            (void)c->Send(net::MessageType::KeyframeRequest, net::EncodeU8(static_cast<std::uint8_t>(net::KeyframeReason::FramesDropped)));
        };
        udp::ReassemblyLimits lim;
        lim.startAwaitingKeyframe = true;
        lim.nackEnabled = true;
        auto client = udp::UdpMediaClient::Create("127.0.0.1", *o, std::move(cb), lim);
        security::SecureZero(o->key.data(), o->key.size());
        if (!client || !(*client)->Probe(1500)) {
            if (client) (*client)->Stop();
            ++probeFailures;
            (void)p.ch->Send(net::MessageType::UdpStatus,
                             net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Fallback, net::UdpFallbackReason::ProbeTimeout}));
            return false;
        }
        (*client)->ActivateVideo(NowUs());
        {
            std::lock_guard lock(mu);
            udpc = std::move(*client);
        }
        active = true;
        if (reprobe) ++recoveries;
        (void)p.ch->Send(net::MessageType::UdpStatus, net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Active, {}}));
        return true;
    }

    void DropUdp() {
        std::unique_ptr<udp::UdpMediaClient> old;
        {
            std::lock_guard lock(mu);
            old.swap(udpc);
        }
        active = false;
        if (old) old->Stop();
    }

    void Start() {
        offersSeen = p.udpOffers.load();
        worker = std::jthread([this](std::stop_token st) {
            int hostFallbacksSeen = hostFallbacks.load();
            while (!st.stop_requested()) {
                std::this_thread::sleep_for(50ms);
                const auto now = NowUs();
                std::int64_t lastRx = 0;
                {
                    std::lock_guard lock(mu);
                    if (udpc) lastRx = udpc->Stats().lastRxUs;
                }
                if (active.load() && now - lastRx > net::kClientUdpSilenceUs) {
                    ++fallbacks;
                    DropUdp();
                    (void)p.ch->Send(net::MessageType::UdpStatus,
                                     net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Fallback, net::UdpFallbackReason::ClientRxTimeout}));
                }
                if (const int hf = hostFallbacks.load(); hf != hostFallbacksSeen) {
                    hostFallbacksSeen = hf;
                    if (active.load()) ++fallbacks;
                    DropUdp();  // "host switched media back to TCP-TLS"
                }
                if (const int offers = p.udpOffers.load(); offers != offersSeen && !active.load()) {
                    offersSeen = offers;
                    (void)Activate(true);
                }
            }
        });
    }

    void Stop() {
        if (worker.joinable()) {
            worker.request_stop();
            worker.join();
        }
        DropUdp();
    }
};

void StartUdpSession(CoordHost& h, Peer& c, ResilientClient& rc, const std::string& name) {
    ASSERT_TRUE(c.Connect(h, name));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 3000));
    ASSERT_TRUE(c.SendPrefs(net::kPrefFlagUdpMedia | net::kPrefFlagUdpV2));
    ASSERT_TRUE(WaitFor([&] { return c.udpOffers.load() >= 1; }, 3000));
    ASSERT_TRUE(rc.Activate(false));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().transport == net::UdpTransportState::UdpActive; }, 3000));
    rc.Start();
    ASSERT_TRUE(c.Launch());
    ASSERT_TRUE(WaitFor([&] { return rc.delivered.load() >= 30; }, 5000)) << "delivered=" << rc.delivered.load();
}

}  // namespace

// ---- thresholds and policy ---------------------------------------------------------------------------------

TEST(R70Stage1Policy, TolerantThresholds) {
    EXPECT_EQ(net::kClientUdpSilenceUs, 4'500'000);
    EXPECT_EQ(net::kHostUdpSilenceUs, 5'500'000);
    EXPECT_GT(net::kHostVideoStallWindowUs, net::kHostUdpSilenceUs);
    EXPECT_GT(net::kHostUdpSilenceUs, net::kClientUdpSilenceUs);  // the client notices first and tells the Host
    const HostConfig cfg;
    EXPECT_EQ(cfg.udpReprobeInitialMs, 20'000u);
    EXPECT_EQ(cfg.udpReprobeMaxMs, 60'000u);
}

TEST(R70Stage1Policy, AutoReconnectOnlyAfterNetworkDrop) {
    using client::SessionEndCause;
    EXPECT_TRUE(client::ShouldAutoReconnect(SessionEndCause::NetworkError, true, false));
    EXPECT_FALSE(client::ShouldAutoReconnect(SessionEndCause::NetworkError, false, false));  // setting off
    EXPECT_FALSE(client::ShouldAutoReconnect(SessionEndCause::NetworkError, true, true));   // user cancelled
    for (auto c : {SessionEndCause::HostClosed, SessionEndCause::HostStopped, SessionEndCause::UserDisconnect, SessionEndCause::UserCloseGame,
                   SessionEndCause::AuthDenied, SessionEndCause::ProtocolError}) {
        EXPECT_FALSE(client::ShouldAutoReconnect(c, true, false)) << client::ToString(c);
    }
    EXPECT_EQ(client::ClassifyHostDisconnect(static_cast<std::uint8_t>(net::DisconnectReason::HostStopped)), SessionEndCause::HostStopped);
    EXPECT_EQ(client::ClassifyHostDisconnect(static_cast<std::uint8_t>(net::DisconnectReason::KickedByHost)), SessionEndCause::HostClosed);
    EXPECT_EQ(client::ClassifyHostDisconnect(static_cast<std::uint8_t>(net::DisconnectReason::Normal)), SessionEndCause::HostClosed);
    const std::int64_t expect[] = {1000, 2000, 4000, 6000, 8000};
    for (int a = 1; a <= client::kAutoReconnectMaxAttempts; ++a) EXPECT_EQ(client::AutoReconnectDelayMs(a), expect[a - 1]);
    EXPECT_EQ(client::AutoReconnectDelayMs(9), 8000);
    EXPECT_EQ(client::ReconnectBanner(2, 5, true), L"Conexão perdida — reconectando (tentativa 2/5)...");
}

TEST(R70Stage1Policy, AutoReconnectSettingDefaultsOnAndPersists) {
    EXPECT_TRUE(client::ClientSettings{}.autoReconnect);
    const auto off = client::ParseSettings("auto_reconnect = false\n");
    EXPECT_FALSE(off.autoReconnect);
    EXPECT_NE(client::SerializeSettings(off).find("auto_reconnect = false"), std::string::npos);
    EXPECT_FALSE(client::ParseSettings(client::SerializeSettings(off)).autoReconnect);
}

// ---- UDP loopback ------------------------------------------------------------------------------------------

// A 2.5 s blackout (both directions) is shorter than both silence thresholds: media stays on UDP-GCM and
// resumes with intact frames.
TEST(R70Stage1Udp, BriefBlackoutStaysOnUdpGcm) {
    DataDirSandbox sandbox("r70-blip");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47970);
    h.closeDelay = 50ms;
    ASSERT_TRUE(h.server->Start().has_value());
    Peer c;
    ResilientClient rc(c);
    StartUdpSession(h, c, rc, "r70-blip");
    {
        Blackout b;
        std::this_thread::sleep_for(2500ms);
    }
    const int before = rc.delivered.load();
    ASSERT_TRUE(WaitFor([&] { return rc.delivered.load() >= before + 30; }, 5000)) << "video did not resume on UDP";
    std::this_thread::sleep_for(1s);
    const auto st = h.server->Stats();
    std::printf("[R70-BLIP] 2.5 s blackout: transport=%s fallbacks=%llu client fallbacks=%d delivered=%d corrupt=%d\n",
                std::string(net::ToString(st.transport)).c_str(), static_cast<unsigned long long>(st.udpFallbacks), rc.fallbacks.load(), rc.delivered.load(),
                rc.corrupt.load());
    EXPECT_EQ(st.transport, net::UdpTransportState::UdpActive);
    EXPECT_EQ(st.udpFallbacks, 0u);
    EXPECT_EQ(rc.fallbacks.load(), 0);
    EXPECT_EQ(rc.corrupt.load(), 0);
    rc.Stop();
    c.Close(true);
    EXPECT_TRUE(BackToListening(h));
}

// A 7 s blackout falls back to TCP-TLS (video keeps flowing there); re-probes during the blackout fail
// without counting new fallbacks; once UDP works again a re-probe promotes media back to UDP-GCM.
TEST(R70Stage1Udp, ProlongedBlackoutFallsBackThenReprobePromotesToUdpGcm) {
    DataDirSandbox sandbox("r70-reprobe");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47971, [](HostConfig& cfg) {
        cfg.udpReprobeInitialMs = 1000;  // 20 s / 40 s / 60 s in production
        cfg.udpReprobeMaxMs = 2000;
    });
    h.closeDelay = 50ms;
    ASSERT_TRUE(h.server->Start().has_value());
    Peer c;
    ResilientClient rc(c);
    StartUdpSession(h, c, rc, "r70-reprobe");
    const auto t0 = NowUs();
    int tcpAtFallback = 0;
    {
        Blackout b;
        ASSERT_TRUE(WaitFor([&] { return h.server->Stats().transport != net::UdpTransportState::UdpActive; }, 9000));
        const double detectMs = (NowUs() - t0) / 1000.0;
        std::printf("[R70-REPROBE] blackout detected after %.0f ms -> TCP-TLS\n", detectMs);
        EXPECT_GE(detectMs, 4000.0);  // not the old 2 s client threshold
        tcpAtFallback = c.tcpVideo.load();
        ASSERT_TRUE(WaitFor([&] { return c.tcpVideo.load() >= tcpAtFallback + 30; }, 5000)) << "TCP-TLS video did not flow";
        // Re-probes while UDP is still dead must fail cleanly (media stays on TCP-TLS).
        ASSERT_TRUE(WaitFor([&] { return rc.probeFailures.load() >= 1; }, 8000));
        EXPECT_NE(h.server->Stats().transport, net::UdpTransportState::UdpActive);
    }
    const auto mid = h.server->Stats();
    EXPECT_EQ(mid.udpFallbacks, 1u);  // failed re-probes are not new fallbacks
    const auto tRecover = NowUs();
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().transport == net::UdpTransportState::UdpActive; }, 10000)) << "no UDP re-promotion";
    const double recoverMs = (NowUs() - tRecover) / 1000.0;
    const int deliveredAtPromotion = rc.delivered.load();
    ASSERT_TRUE(WaitFor([&] { return rc.delivered.load() >= deliveredAtPromotion + 30; }, 5000)) << "UDP video did not resume";
    const auto st = h.server->Stats();
    std::printf("[R70-REPROBE] re-promoted to UDP-GCM %.0f ms after the blackout: reprobes=%llu recoveries=%llu fallbacks=%llu "
                "probeFailures=%d delivered=%d corrupt=%d\n",
                recoverMs, static_cast<unsigned long long>(st.udpReprobes), static_cast<unsigned long long>(st.udpRecoveries),
                static_cast<unsigned long long>(st.udpFallbacks), rc.probeFailures.load(), rc.delivered.load(), rc.corrupt.load());
    EXPECT_GE(st.udpRecoveries, 1u);
    EXPECT_GE(rc.recoveries.load(), 1);
    EXPECT_EQ(st.udpFallbacks, 1u);  // cumulative, preserved across the recovery
    EXPECT_GE(st.udpReprobes, 2u);
    EXPECT_EQ(rc.corrupt.load(), 0);
    rc.Stop();
    c.Close(true);
    EXPECT_TRUE(BackToListening(h));
}

// A client that turned UDP off never gets a re-probe after a fallback.
TEST(R70Stage1Udp, NoReprobeWhenClientDisabledUdp) {
    DataDirSandbox sandbox("r70-noreprobe");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47973, [](HostConfig& cfg) {
        cfg.udpReprobeInitialMs = 300;
        cfg.udpReprobeMaxMs = 300;
    });
    h.closeDelay = 50ms;
    ASSERT_TRUE(h.server->Start().has_value());
    Peer c;
    ResilientClient rc(c);
    StartUdpSession(h, c, rc, "r70-noreprobe");
    ASSERT_TRUE(c.SendPrefs(0));  // the user switched "Mídia UDP criptografada" off
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().transport == net::UdpTransportState::TcpOnly; }, 3000));
    const int offers = c.udpOffers.load();
    std::this_thread::sleep_for(1500ms);
    EXPECT_EQ(c.udpOffers.load(), offers);
    EXPECT_EQ(h.server->Stats().udpReprobes, 0u);
    rc.Stop();
    c.Close(true);
    EXPECT_TRUE(BackToListening(h));
}

// ---- auto-reconnect ----------------------------------------------------------------------------------------

// A transient TLS drop (no Disconnect message) is a network error: the policy reconnects, the Host is back
// to Listening, and the reconnected session resumes the same game with video flowing again.
// The user's "Close game & disconnect" and the Host stopping arrive as Disconnect: never auto-reconnect.
TEST(R70Stage1Reconnect, TransientDropReconnectsAndResumesButUserOrHostEndDoesNot) {
    DataDirSandbox sandbox("r70-reconnect");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47972);
    h.closeDelay = 50ms;
    ASSERT_TRUE(h.server->Start().has_value());
    {
        Peer a;
        StartStreaming(h, a, "r70-reconnect");
        a.Close(false);  // the TLS connection drops without a Disconnect message
        EXPECT_FALSE(a.gotDisconnect.load());
    }
    EXPECT_TRUE(client::ShouldAutoReconnect(client::SessionEndCause::NetworkError, true, false));
    ASSERT_TRUE(BackToListening(h, 6000));
    const int sessionsBefore = h.sessionsStarted.load();
    {
        Peer b;  // the reconnect (attempt 1 after 1 s)
        std::this_thread::sleep_for(std::chrono::milliseconds(client::AutoReconnectDelayMs(1)));
        StartStreaming(h, b, "r70-reconnect");  // re-sends the remembered game id: the Host attaches / restarts it
        EXPECT_GT(h.sessionsStarted.load(), sessionsBefore);
        EXPECT_EQ(h.server->Stats().state, host::SessionState::Streaming);
        // The user chooses "Close game & disconnect": the Host answers with Disconnect -> no reconnect.
        ASSERT_TRUE(b.CloseGameAndDisconnect());
        ASSERT_TRUE(WaitFor([&] { return b.gotDisconnect.load(); }, 5000));
        ASSERT_GE(b.disconnectReason.load(), 0);
        const auto cause = client::ClassifyHostDisconnect(static_cast<std::uint8_t>(b.disconnectReason.load()));
        EXPECT_FALSE(client::ShouldAutoReconnect(cause, true, /*userCancelled=*/true));
        EXPECT_FALSE(client::ShouldAutoReconnect(cause, true, false)) << client::ToString(cause);
        b.Close(false);
    }
    ASSERT_TRUE(BackToListening(h, 6000));
    {
        Peer c;
        StartStreaming(h, c, "r70-reconnect");
        h.server->Stop();  // the Host shuts down
        ASSERT_TRUE(WaitFor([&] { return c.gotDisconnect.load(); }, 5000));
        EXPECT_EQ(client::ClassifyHostDisconnect(static_cast<std::uint8_t>(c.disconnectReason.load())), client::SessionEndCause::HostStopped);
        EXPECT_FALSE(client::ShouldAutoReconnect(client::SessionEndCause::HostStopped, true, false));
        c.Close(false);
    }
}

}  // namespace orbit
