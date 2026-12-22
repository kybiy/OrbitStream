// R8.1 Stage 3: Direct-P2P polish. 300 s Client wait with countdown and instant cancel (Mode A), persistent room, saved
// one-click host and automatic reconnection (Mode B). In-memory NATs + a 127.0.0.1 rendezvous: no external network.
#include <gtest/gtest.h>

#include "LoopbackHarness.h"
#include "MockRendezvous.h"
#include "NatSim.h"

#include <fstream>

#include "client/ReconnectPolicy.h"
#include "core/Config.h"
#include "network/DirectController.h"
#include "network/RendezvousClient.h"
#include "security/TrustedHosts.h"

namespace orbit {
using namespace orbit::testing;
using namespace std::chrono_literals;

namespace {
const Ipv4Endpoint kStun{Ip(203, 0, 113, 10), 19302};

// Every call gives a new PC-side socket behind its own cone NAT: what a new DirectLink gets in the real program.
struct NatFactory {
    SimInternet& net;
    std::uint32_t base;
    std::vector<std::unique_ptr<NatSide>> sides;
    std::mutex mu;
    int keepaliveMs = 0;
    NatFactory(SimInternet& n, std::uint32_t b) : net(n), base(b) {}
    net::DirectLinkOptions Make() {
        std::lock_guard lock(mu);
        sides.push_back(std::make_unique<NatSide>(net, base + static_cast<std::uint32_t>(sides.size()), false));
        NatSide* n = sides.back().get();
        net::DirectLinkOptions o;
        o.io = n;
        o.probe = [n] {
            net::NatProbeResult r;
            r.publicEndpoint = n->StunMapping(kStun);
            r.mapping = net::NatMapping::EndpointIndependent;
            return r;
        };
        if (keepaliveMs) {
            o.keepaliveTargets = {kStun};
            o.idleKeepaliveMs = keepaliveMs;
        }
        return o;
    }
    std::size_t Count() {
        std::lock_guard lock(mu);
        return sides.size();
    }
};

std::size_t StunPackets(SimInternet& n) {
    std::lock_guard lock(n.mu);
    return n.boxes[kStun].size();
}
}  // namespace

// ---- Mode A ---------------------------------------------------------------------------------------------------
TEST(R81P2p, ClientWaitsFiveMinutesWithKeepalivesCountdownAndInstantCancel) {
    const net::DirectClientOptions defaults;
    EXPECT_EQ(defaults.punchMs, 300'000);
    EXPECT_EQ(net::DirectLinkOptions{}.idleKeepaliveMs, 15'000);

    SimInternet inet;
    NatFactory hostNat(inet, Ip(100, 64, 1, 1)), clientNat(inet, Ip(177, 20, 1, 1));
    clientNat.keepaliveMs = 50;
    auto hl = net::DirectLink::Open(net::PunchRole::Host, hostNat.Make());
    ASSERT_TRUE(hl.has_value());
    const auto offer = net::EncodeOfferToken((*hl)->MakeOffer(std::array<std::uint8_t, 32>{1, 2, 3}));

    net::DirectController c;
    std::atomic<int> connected{0};
    c.BeginClient(offer, {}, [&](std::shared_ptr<net::DirectLink>) { ++connected; }, clientNat.Make());
    ASSERT_TRUE(WaitFor([&] { return c.View().state == net::DirectState::Punching; }, 3000));
    const auto v = c.View();
    EXPECT_GE(v.SecondsLeft(NowUs()), 298);
    EXPECT_LE(v.SecondsLeft(NowUs()), 300);
    EXPECT_TRUE(v.token.starts_with("OSA1-"));
    const auto before = StunPackets(inet);
    EXPECT_TRUE(WaitFor([&] { return StunPackets(inet) >= before + 4; }, 3000)) << "STUN keepalives must go on while waiting";

    const auto t0 = NowUs();
    c.Cancel();
    EXPECT_LT(NowUs() - t0, 500'000);
    EXPECT_EQ(c.View().state, net::DirectState::Cancelled);
    EXPECT_EQ(c.View().SecondsLeft(NowUs()), 0);
    EXPECT_EQ(connected.load(), 0);
    (*hl)->Close();
}

TEST(R81P2p, ModeAConnectsWhenTheAnswerIsPastedLateAndTheLinkIsThereOnConnected) {
    SimInternet inet;
    NatFactory hostNat(inet, Ip(100, 64, 2, 1)), clientNat(inet, Ip(177, 20, 2, 1));
    net::DirectController host, client;
    std::mutex mu;
    std::shared_ptr<net::DirectLink> hl, cl;
    host.BeginHost({9}, {}, [&](std::shared_ptr<net::DirectLink> l) { std::lock_guard lock(mu); hl = std::move(l); }, hostNat.Make());
    ASSERT_TRUE(WaitFor([&] { return host.View().state == net::DirectState::WaitingPeer; }, 3000));
    EXPECT_GT(host.View().SecondsLeft(NowUs()), 590);
    client.BeginClient(host.View().token, {}, [&](std::shared_ptr<net::DirectLink> l) { std::lock_guard lock(mu); cl = std::move(l); }, clientNat.Make());
    ASSERT_TRUE(WaitFor([&] { return client.View().state == net::DirectState::Punching; }, 3000));
    std::this_thread::sleep_for(1500ms);  // the person carries the answer
    host.SubmitAnswer(client.View().token);
    ASSERT_TRUE(WaitFor([&] { return client.View().state == net::DirectState::Connected; }, 8000)) << client.View().error;
    {
        std::lock_guard lock(mu);
        EXPECT_NE(cl, nullptr);  // whoever sees Connected finds the link (R8.0 published the state first)
    }
    ASSERT_TRUE(WaitFor([&] { return host.View().state == net::DirectState::Connected; }, 8000));
    EXPECT_EQ(client.View().payloadBudget, net::kDirectUdpPayload);
    client.Cancel();
    host.Cancel();
    cl->Close();
    hl->Close();
}

// ---- saved hosts ----------------------------------------------------------------------------------------------
TEST(R81P2p, SavedHostKeepsModeUrlAndRoom) {
    DataDirSandbox sandbox("r81-trusted");
    const auto file = sandbox.dir / "trusted_hosts.conf";
    security::TrustedHosts a;
    security::TrustedHost b;
    b.address = "p2p-0123456789abcdef";
    b.port = 47900;
    b.fingerprintHex = std::string(64, 'a');
    b.directP2p = true;
    b.rendezvousUrl = "https://x.workers.dev";
    b.rendezvousRoom = "ABCDEFGH2345";
    a.Upsert(b);
    auto modeA = b;
    modeA.address = "p2p-ffff";
    modeA.rendezvousUrl.clear();
    modeA.rendezvousRoom.clear();
    a.Upsert(modeA);
    security::TrustedHost tcp;
    tcp.address = "100.64.0.9";
    tcp.port = 47900;
    tcp.fingerprintHex = std::string(64, 'b');
    a.Upsert(tcp);
    ASSERT_TRUE(a.Save(file).has_value());
    security::TrustedHosts r;
    ASSERT_TRUE(r.Load(file).has_value());
    ASSERT_EQ(r.List().size(), 3u);
    const auto got = r.Find(b.address, 47900);
    ASSERT_TRUE(got.has_value());
    EXPECT_TRUE(got->OneClickDirect());
    EXPECT_EQ(got->rendezvousUrl, b.rendezvousUrl);
    EXPECT_EQ(got->rendezvousRoom, b.rendezvousRoom);
    EXPECT_TRUE(r.Find("p2p-ffff", 47900)->directP2p);
    EXPECT_FALSE(r.Find("p2p-ffff", 47900)->OneClickDirect());
    EXPECT_FALSE(r.Find("100.64.0.9", 47900)->directP2p);
    {
        // A file from R8.0 (no mode) stays a TCP-TLS host; a bad URL is dropped.
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << "[host]\nname = Old\naddress = 10.0.0.2\nport = 47900\nfingerprint = " << std::string(64, 'c') << "\n"
            << "[host]\naddress = p2p-x\nport = 47900\nfingerprint = " << std::string(64, 'd')
            << "\nconnection_mode = direct-p2p\nrendezvous_url = file:///c:/x\nrendezvous_room = ABCDEFGH\n";
    }
    ASSERT_TRUE(r.Load(file).has_value());
    EXPECT_FALSE(r.Find("10.0.0.2", 47900)->directP2p);
    EXPECT_FALSE(r.Find("p2p-x", 47900)->OneClickDirect());
}

TEST(R81P2p, HostRoomIsPersistentAndPolicyKeepsModeAManual) {
    HostConfig c;
    const auto room = net::RendezvousClient::NewRoomCode(12);
    EXPECT_EQ(room.size(), 12u);
    EXPECT_TRUE(net::RendezvousClient::ValidRoom(room));
    EXPECT_EQ(net::RendezvousClient::NewRoomCode().size(), 8u);
    ASSERT_TRUE(ApplyHostSetting(c, "rendezvous_room", room).has_value());
    EXPECT_EQ(c.rendezvousRoom, room);
    EXPECT_TRUE(client::CanReconnectUnattended(false, false));  // TCP-TLS as before
    EXPECT_TRUE(client::CanReconnectUnattended(true, true));    // Mode B
    EXPECT_FALSE(client::CanReconnectUnattended(true, false));  // Mode A: nobody to carry the codes
}

// ---- Mode B end to end ------------------------------------------------------------------------------------------
TEST(R81P2p, OneClickThenDropThenAutomaticReexchangeResumesTheStream) {
    DataDirSandbox sandbox("r81-modeb");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    MockRendezvous rdv;
    rdv.refuseBusyRoom = true;  // also works with the Worker people deployed for R8.0
    CoordHost h(47985);
    ASSERT_TRUE(h.server->Start().has_value());
    SimInternet inet;
    NatFactory hostNat(inet, Ip(100, 64, 3, 1)), clientNat(inet, Ip(177, 20, 3, 1));

    const std::string room = net::RendezvousClient::NewRoomCode(12);
    net::DirectController host;
    net::DirectHostService sv;
    sv.room = room;
    sv.answerPollMs = 100;
    sv.options = [&] { return hostNat.Make(); };
    sv.sessionActive = [&] {
        const auto s = h.server->Stats().state;
        return s == host::SessionState::Streaming || s == host::SessionState::Handshaking;
    };
    host.BeginHostService(h.fp, rdv.Url(), sv, [&](std::shared_ptr<net::DirectLink> l) {
        host::StreamServer::DirectMediaOptions media;
        media.socketFactory = [l] { return l->OpenMediaSocket(); };
        media.payloadBudget = l->PayloadBudget();
        (void)h.server->ServeDirectStream(l->OpenControlStream(), "p2p", std::move(media));
    });

    // The saved card: only URL + room, no code.
    net::DirectController client;
    std::string lastOffer;
    std::mutex mu;
    std::shared_ptr<net::DirectLink> link;
    auto connect = [&]() -> std::string {
        net::DirectClientOptions w;
        w.skipOffer = lastOffer;
        w.offerPollMs = 100;
        client.BeginClient(room, rdv.Url(), [&](std::shared_ptr<net::DirectLink> l) { std::lock_guard lock(mu); link = std::move(l); }, clientNat.Make(), w);
        (void)WaitFor([&] { const auto s = client.View().state; return s == net::DirectState::Connected || s == net::DirectState::Failed; }, 30'000);
        lastOffer = client.LastOffer();
        return client.View().state == net::DirectState::Connected ? std::string{} : client.View().error + " (not connected)";
    };
    auto stream = [&](Peer& p, const char* name) {
        p.directMedia = [l = link] { return l->OpenMediaSocket(); };
        p.directPort = link->Peer().port;
        const auto ip = link->Peer().ip;
        p.udpHostAddress = std::to_string(ip >> 24) + "." + std::to_string(ip >> 16 & 255) + "." + std::to_string(ip >> 8 & 255) + "." + std::to_string(ip & 255);
        ASSERT_TRUE(p.ConnectOver(h, name, link->OpenControlStream()));
        ASSERT_TRUE(p.ActivateUdp(h));
        ASSERT_TRUE(p.Launch());
        ASSERT_TRUE(WaitFor([&] { return p.delivered.load() >= 30; }, 10'000));
    };
    ASSERT_EQ(connect(), "");
    const std::string firstOffer = lastOffer;
    {
        Peer p;
        stream(p, "r81-first");
        if (HasFatalFailure()) return;
        EXPECT_EQ(h.server->Stats().udpPayloadBudget, 1380u);
        p.Close(false);  // the network vanished: no Disconnect
    }
    link->Close();
    link.reset();

    const auto t0 = NowUs();
    std::string err = "never tried";
    int attempt = 1;
    for (; attempt <= client::kAutoReconnectMaxAttempts; ++attempt) {  // exactly the Client's loop
        std::this_thread::sleep_for(std::chrono::milliseconds(client::AutoReconnectDelayMs(attempt)));
        err = connect();
        if (err.empty()) break;
    }
    ASSERT_EQ(err, "");
    EXPECT_NE(lastOffer, firstOffer);     // fresh nonce and candidates, never the consumed ones
    EXPECT_GE(hostNat.Count(), 2u);       // new socket + new STUN probe on the Host
    EXPECT_EQ(clientNat.Count(), static_cast<std::size_t>(attempt) + 1);
    {
        Peer p;
        stream(p, "r81-back");
        if (HasFatalFailure()) return;
        EXPECT_EQ(h.server->Stats().udpPayloadBudget, 1380u);
        EXPECT_EQ(p.tcpVideo.load(), 0);
        std::printf("[R81-P2P] stream back %.1f s after the drop (attempt %d), rendezvous puts=%d gets=%d\n", static_cast<double>(NowUs() - t0) / 1e6,
                    attempt, rdv.puts.load(), rdv.gets.load());
        p.Close(true);
    }
    host.Cancel();
    EXPECT_EQ(rdv.Value(room), "");  // cancelling withdraws the offer
    h.server->Stop();
    client.Cancel();
    link->Close();
}

TEST(R81P2p, ClientDropsAStaleOfferAsSoonAsTheHostPublishesANewOne) {
    net::WinsockScope wsa;
    MockRendezvous rdv;
    SimInternet inet;
    NatFactory hostNat(inet, Ip(100, 64, 4, 1)), clientNat(inet, Ip(177, 20, 4, 1)), deadNat(inet, Ip(100, 64, 9, 1));
    const std::string room = "STALEROOM234";
    auto dead = net::DirectLink::Open(net::PunchRole::Host, deadNat.Make());
    ASSERT_TRUE(dead.has_value());
    rdv.Preload(room, net::EncodeOfferToken((*dead)->MakeOffer(std::array<std::uint8_t, 32>{7})));

    net::DirectController host, client;
    auto opts = clientNat.Make();
    client.BeginClient(room, rdv.Url(), {}, opts);
    ASSERT_TRUE(WaitFor([&] { return client.View().state == net::DirectState::Punching; }, 3000));
    net::DirectHostService sv;
    sv.room = room;
    sv.answerPollMs = 100;
    sv.options = [&] { return hostNat.Make(); };
    std::atomic<bool> live{true};
    sv.sessionActive = [&] { return live.load(); };
    host.BeginHostService({7}, rdv.Url(), sv, {});
    EXPECT_TRUE(WaitFor([&] { return client.View().state == net::DirectState::Connected; }, 15'000)) << client.View().error;
    EXPECT_TRUE(WaitFor([&] { return host.View().state == net::DirectState::Connected; }, 5000));
    client.Cancel();
    host.Cancel();
    (*dead)->Close();
}

TEST(R81P2p, HostServiceSurvivesARendezvousOutageAndCancelsAtOnce) {
    net::WinsockScope wsa;
    MockRendezvous rdv;
    rdv.down = true;
    SimInternet inet;
    NatFactory hostNat(inet, Ip(100, 64, 5, 1));
    net::DirectController host;
    net::DirectHostService sv;
    sv.room = "OUTAGEROOM23";
    sv.retryMs = 100;
    sv.answerPollMs = 50;
    sv.offerLifeMs = 700;  // several offer generations within the test
    sv.options = [&] { return hostNat.Make(); };
    host.BeginHostService({7}, rdv.Url(), sv, {});
    ASSERT_TRUE(WaitFor([&] { return !host.View().error.empty(); }, 5000));
    EXPECT_TRUE(host.View().service);
    rdv.down = false;
    ASSERT_TRUE(WaitFor([&] { return host.View().state == net::DirectState::WaitingPeer; }, 8000));
    EXPECT_TRUE(host.View().error.empty());
    const auto first = host.View().token;
    ASSERT_TRUE(WaitFor([&] { return host.View().state == net::DirectState::WaitingPeer && host.View().token != first; }, 5000));  // same room, new link
    EXPECT_EQ(host.View().room, "OUTAGEROOM23");
    const auto t0 = NowUs();
    host.RequestCancel();
    EXPECT_LT(NowUs() - t0, 50'000);  // never blocks the window thread
    EXPECT_EQ(host.View().state, net::DirectState::Cancelled);
    host.Cancel();
    EXPECT_FALSE(host.View().service);
}

}  // namespace orbit
