// R8.0 Stage 2: reliable control stream over the punched UDP socket, and the real StreamServer session (TLS with the
// Host RSA identity + fingerprint pinning, OrbitStream pairing, control, video, close-and-disconnect) over it with
// ZERO TCP sockets, through a simulated dual cone-NAT. Offline only.
#include "LoopbackHarness.h"
#include "MockRendezvous.h"
#include "NatSim.h"

#include <future>
#include <random>

#include "network/DirectP2p.h"
#include "network/ReliableUdpChannel.h"
#include "network/RendezvousClient.h"

namespace orbit {
using namespace std::chrono_literals;
using namespace orbit::testing;
using net::Ipv4Endpoint;

namespace {

net::PunchNonce TestNonce(std::uint8_t seed) {
    net::PunchNonce n{};
    for (std::size_t i = 0; i < n.size(); ++i) n[i] = static_cast<std::uint8_t>(seed + 17 * i);
    return n;
}

// Point-to-point link with loss and reordering (no NAT), for the channel's own guarantees.
struct LossyLink {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<net::DatagramIo::Datagram> toA, toB;
    std::uint32_t lossPerMille = 0, reorderPerMille = 0;
    std::minstd_rand rng{777};
    std::atomic<int> dropped{0};
    struct End final : net::DatagramIo {
        LossyLink& l;
        bool isA;
        Ipv4Endpoint self, other;
        End(LossyLink& link, bool a, Ipv4Endpoint s, Ipv4Endpoint o) : l(link), isA(a), self(s), other(o) {}
        bool Send(const Ipv4Endpoint&, std::span<const std::uint8_t> b, bool) override {
            std::lock_guard lock(l.mu);
            if (l.rng() % 1000 < l.lossPerMille) {
                ++l.dropped;
                return true;
            }
            auto& q = isA ? l.toB : l.toA;
            net::DatagramIo::Datagram d{self, std::vector<std::uint8_t>(b.begin(), b.end())};
            if (!q.empty() && l.rng() % 1000 < l.reorderPerMille) {
                q.insert(q.end() - 1, std::move(d));  // overtakes the previous datagram
            } else {
                q.push_back(std::move(d));
            }
            l.cv.notify_all();
            return true;
        }
        std::optional<Datagram> Recv(int timeoutMs) override {
            std::unique_lock lock(l.mu);
            auto& q = isA ? l.toA : l.toB;
            if (!l.cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return !q.empty(); })) return std::nullopt;
            auto d = std::move(q.front());
            q.pop_front();
            return d;
        }
    };
};

std::vector<std::uint8_t> Pattern(std::size_t n, std::uint32_t seed) {
    std::vector<std::uint8_t> v(n);
    std::minstd_rand r(seed);
    for (auto& b : v) b = static_cast<std::uint8_t>(r());
    return v;
}

std::vector<std::uint8_t> ReadExactly(net::ByteStream& s, std::size_t n, std::uint32_t timeoutMs) {
    std::vector<std::uint8_t> out;
    const auto until = NowUs() + static_cast<std::int64_t>(timeoutMs) * 1000;
    std::uint8_t buf[4096];
    while (out.size() < n && NowUs() < until) {
        auto r = s.Receive(buf, 100);
        if (!r) {
            if (r.error().code == ErrorCode::Timeout) continue;
            break;
        }
        out.insert(out.end(), buf, buf + *r);
    }
    return out;
}

}  // namespace

// Ordered, byte-exact delivery both ways under 5 % loss + 20 % reordering, multi-segment (like a big GameCatalog).
TEST(R80Reliable, OrderedDeliveryUnderLossAndReordering) {
    LossyLink link;
    link.lossPerMille = 50;
    link.reorderPerMille = 200;
    const Ipv4Endpoint a{Ip(10, 0, 0, 1), 1000}, b{Ip(10, 0, 0, 2), 2000};
    LossyLink::End ea(link, true, a, b), eb(link, false, b, a);
    const auto n = TestNonce(1);
    {
        net::ReliableUdpChannel ca(ea, b, n, net::PunchRole::Host), cb(eb, a, n, net::PunchRole::Client);
        const auto big = Pattern(300'000, 1), reply = Pattern(40'000, 2);
        auto fa = std::async(std::launch::async, [&] { return ca.SendAll({big}); });
        ASSERT_TRUE(cb.SendAll({std::span(reply).first(10'000), std::span(reply).subspan(10'000)}).has_value());
        EXPECT_EQ(ReadExactly(cb, big.size(), 20'000), big);
        EXPECT_EQ(ReadExactly(ca, reply.size(), 20'000), reply);
        EXPECT_TRUE(fa.get().has_value());
        const auto sa = ca.Stats();
        std::printf("[R80-RUDP] 300 KB @5%% loss/20%% reorder: %llu segments, %llu retransmits, srtt %.2f ms, dropped %d\n",
                    static_cast<unsigned long long>(sa.segmentsSent), static_cast<unsigned long long>(sa.retransmits), sa.srttMs,
                    link.dropped.load());
        EXPECT_GT(sa.retransmits, 0u);
        EXPECT_GT(cb.Stats().outOfOrder, 0u);
    }
}

// Off-path injection (no nonce) and foreign datagrams never reach the byte stream; FIN closes the peer cleanly
// only after all data arrived.
TEST(R80Reliable, RejectsInjectionRoutesForeignAndClosesAfterData) {
    LossyLink link;
    const Ipv4Endpoint a{Ip(10, 0, 0, 1), 1000}, b{Ip(10, 0, 0, 2), 2000};
    LossyLink::End ea(link, true, a, b), eb(link, false, b, a);
    std::atomic<int> foreign{0};
    auto ca = std::make_unique<net::ReliableUdpChannel>(ea, b, TestNonce(2), net::PunchRole::Host);
    net::ReliableUdpChannel cb(eb, a, TestNonce(2), net::PunchRole::Client, {}, [&](net::DatagramIo::Datagram&&) { ++foreign; });
    // A forged segment from the right address but keyed with another nonce, then a UDP-GCM-like datagram.
    auto forger = std::make_unique<net::ReliableUdpChannel>(ea, b, TestNonce(99), net::PunchRole::Host);
    ASSERT_TRUE(forger->SendAll({Pattern(50, 9)}).has_value());
    (void)ea.Send(b, std::vector<std::uint8_t>(80, 0x5A), false);
    std::this_thread::sleep_for(150ms);
    EXPECT_GT(cb.Stats().rejected, 0u);
    EXPECT_GE(foreign.load(), 1);
    forger.reset();  // two readers on one endpoint would steal each other's datagrams
    const auto data = Pattern(20'000, 3);
    ASSERT_TRUE(ca->SendAll({data}).has_value());
    ca.reset();  // Shutdown + bounded drain: FIN only after every byte is acknowledged
    EXPECT_EQ(ReadExactly(cb, data.size(), 5000), data);
    std::uint8_t one[1];
    const auto end = cb.Receive(one, 2000);
    ASSERT_FALSE(end.has_value());
    EXPECT_EQ(end.error().code, ErrorCode::Closed);
}

// End to end, no TCP: STUN-like mapping -> simultaneous punch through two cone NATs (2 % loss) -> reliable stream ->
// Schannel TLS pinned to the Host fingerprint -> OrbitStream pairing -> control + video -> close-and-disconnect.
TEST(R80Direct, FullSessionOverPunchedUdpWithoutTcp) {
    DataDirSandbox sandbox("r80-direct");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47978);
    h.closeDelay = 50ms;
    h.server->SetHostEncodeMask(kCodecMaskAll);
    h.coord->SetHostEncodeMask(kCodecMaskAll);
    ASSERT_TRUE(h.server->Start().has_value());

    SimInternet inet;
    inet.lossPerMille = 20;
    NatSide hostNat(inet, Ip(100, 101, 224, 50), false), clientNat(inet, Ip(177, 20, 30, 40), false);
    const Ipv4Endpoint stun{Ip(203, 0, 113, 10), 19302};
    const auto hostPub = hostNat.StunMapping(stun), clientPub = clientNat.StunMapping(stun);
    const auto nonce = TestNonce(5);
    auto fh = std::async(std::launch::async, [&] { return net::PunchHole(hostNat, std::vector{clientPub}, nonce, net::PunchRole::Host, 5000); });
    const auto pc = net::PunchHole(clientNat, std::vector{hostPub}, nonce, net::PunchRole::Client, 5000);
    const auto ph = fh.get();
    ASSERT_TRUE(pc.has_value() && ph.has_value());

    ASSERT_TRUE(h.server->ServeDirectStream(std::make_unique<net::ReliableUdpChannel>(hostNat, ph->peer, nonce, net::PunchRole::Host),
                                            "p2p:" + ph->peer.ToString())
                    .has_value());
    // Wrong pinned fingerprint first? No: one session at a time. Pinning is checked by the real fingerprint below.
    auto tls = security::TlsChannel::Connect(std::make_unique<net::ReliableUdpChannel>(clientNat, pc->peer, nonce, net::PunchRole::Client),
                                             h.fp, 8000);
    ASSERT_TRUE(tls.has_value()) << tls.error().Describe();
    net::MessageChannel ch(std::move(*tls));
    ASSERT_TRUE(net::RunClientHandshake(ch, h.code, "r80-direct", 8000, 8000).has_value());
    net::ClientPreferencesMsg prefs;
    prefs.preferredCodec = 1;
    prefs.flags = net::kPrefFlagCodecCaps;  // no UDP-GCM flag: media rides the reliable stream in this test
    ASSERT_TRUE(ch.Send(net::MessageType::ClientPreferences, net::Encode(prefs)).has_value());
    ASSERT_TRUE(ch.Send(net::MessageType::LaunchGameRequest, net::Encode(net::LaunchGameRequestMsg{"r544-fake-game"})).has_value());
    int video = 0, keyframes = 0;
    bool codecCaps = false;
    const auto until = NowUs() + 12'000'000;
    while (NowUs() < until && video < 40) {
        auto m = ch.Receive(100);
        ASSERT_TRUE(m.has_value()) << m.error().Describe();
        if (!*m) continue;
        switch ((*m)->header.type) {
            case net::MessageType::CodecCaps:
                codecCaps = true;
                (void)ch.Send(net::MessageType::CodecCaps, net::Encode(net::CodecCapsMsg{kCodecMaskH264, 0}));
                break;
            case net::MessageType::VideoFrame: {
                ++video;
                if (auto vh = net::DecodeVideoFrameHeader((*m)->payload); vh && vh->keyframe) ++keyframes;
                break;
            }
            case net::MessageType::Ping: (void)ch.Send(net::MessageType::Pong, (*m)->payload); break;
            default: break;
        }
    }
    EXPECT_TRUE(codecCaps);
    EXPECT_GE(video, 40);
    EXPECT_GE(keyframes, 1);
    EXPECT_EQ(h.coord->ResolveLaunchCodec().codec, VideoCodec::H264);
    std::printf("[R80-DIRECT] session over punched UDP: %d video frames (%d key), NAT loss dropped %d datagrams\n", video, keyframes,
                inet.droppedLoss.load());
    // Close game + disconnect, authenticated, then the server returns to listening.
    ASSERT_TRUE(ch.Send(net::MessageType::StopGameRequest, net::EncodeU8(net::kStopGameAndDisconnect)).has_value());
    bool gotDisconnect = false;
    const auto until2 = NowUs() + 8'000'000;
    while (NowUs() < until2 && !gotDisconnect) {
        auto m = ch.Receive(100);
        if (!m) break;  // closed after the Disconnect
        if (*m && (*m)->header.type == net::MessageType::Disconnect) gotDisconnect = true;
    }
    EXPECT_TRUE(gotDisconnect);
    ch.Shutdown();
    EXPECT_TRUE(BackToListening(h, 12'000));
    h.server->Stop();  // joins the session thread before the simulated network (declared after the host) is destroyed
}

// TLS over the punched stream refuses a Host whose certificate does not match the pinned fingerprint.
TEST(R80Direct, WrongPinnedFingerprintIsRejected) {
    DataDirSandbox sandbox("r80-direct-fp");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47979);
    ASSERT_TRUE(h.server->Start().has_value());
    LossyLink link;
    const Ipv4Endpoint a{Ip(10, 0, 0, 1), 1000}, b{Ip(10, 0, 0, 2), 2000};
    LossyLink::End ea(link, true, a, b), eb(link, false, b, a);
    const auto nonce = TestNonce(6);
    ASSERT_TRUE(h.server->ServeDirectStream(std::make_unique<net::ReliableUdpChannel>(ea, b, nonce, net::PunchRole::Host), "p2p:test").has_value());
    auto wrong = h.fp;
    wrong[0] ^= 0xFF;
    auto tls = security::TlsChannel::Connect(std::make_unique<net::ReliableUdpChannel>(eb, a, nonce, net::PunchRole::Client), wrong, 8000);
    EXPECT_FALSE(tls.has_value());
    EXPECT_TRUE(BackToListening(h, 15'000));
    h.server->Stop();  // joins the session thread before the simulated network (declared after the host) is destroyed
}

// ---- Mode A tokens ------------------------------------------------------------------------------------------
TEST(R80Token, OfferAndAnswerRoundTripTamperAndMismatch) {
    net::DirectOffer o;
    o.nat = net::NatMapping::EndpointIndependent;
    for (int i = 0; i < 32; ++i) o.fingerprint[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(0xA0 + i);
    o.nonce = TestNonce(9);
    o.candidates = {{Ip(177, 20, 30, 40), 51234}, {Ip(192, 168, 0, 12), 51234}};
    const std::string t = net::EncodeOfferToken(o);
    ASSERT_EQ(t.rfind("OSO1-", 0), 0u);
    std::printf("[R80-TOKEN] offer token %zu chars\n", t.size());
    // Pasted with line breaks / spaces / quotes still decodes.
    std::string noisy = " \"" + t.substr(0, 20) + "\r\n " + t.substr(20) + "\"\n";
    for (const std::string* s : std::vector<const std::string*>{&t, &noisy}) {
        const auto d = net::DecodeOfferToken(*s);
        ASSERT_TRUE(d.has_value()) << d.error().Describe();
        EXPECT_EQ(d->nonce, o.nonce);
        EXPECT_EQ(d->fingerprint, o.fingerprint);
        ASSERT_EQ(d->candidates.size(), 2u);
        EXPECT_EQ(d->candidates[0].ToString(), o.candidates[0].ToString());
        EXPECT_EQ(d->nat, net::NatMapping::EndpointIndependent);
    }
    // Any single-character change, truncation, wrong kind or empty input is rejected (never a wrong endpoint).
    int rejected = 0, total = 0;
    for (std::size_t i = 5; i < t.size(); ++i) {
        std::string bad = t;
        bad[i] = bad[i] == 'A' ? 'B' : 'A';
        ++total;
        if (!net::DecodeOfferToken(bad).has_value()) ++rejected;
    }
    EXPECT_EQ(rejected, total);
    EXPECT_FALSE(net::DecodeOfferToken(t.substr(0, t.size() - 3)).has_value());
    EXPECT_FALSE(net::DecodeOfferToken("").has_value());
    EXPECT_FALSE(net::DecodeAnswerToken(t).has_value());
    EXPECT_FALSE(net::DecodeOfferToken("OSO1-" + std::string(400, 'A')).has_value());

    net::DirectAnswer a;
    a.nat = net::NatMapping::EndpointDependent;
    a.nonceTag = net::NonceTag(o.nonce);
    a.candidates = {{Ip(100, 101, 224, 50), 40000}};
    const auto at = net::EncodeAnswerToken(a);
    const auto da = net::DecodeAnswerToken(at);
    ASSERT_TRUE(da.has_value());
    EXPECT_EQ(da->nonceTag, a.nonceTag);
    EXPECT_FALSE(net::DecodeOfferToken(at).has_value());
    // Answer of ANOTHER offer is refused by the Host link.
    SimInternet inet;
    NatSide n(inet, Ip(1, 2, 3, 4), false);
    net::DirectLinkOptions opt;
    opt.io = &n;
    opt.probe = [&] { return net::NatProbeResult{{}, Ipv4Endpoint{Ip(1, 2, 3, 4), 1111}, net::NatMapping::EndpointIndependent, {}}; };
    auto link = net::DirectLink::Open(net::PunchRole::Host, opt);
    ASSERT_TRUE(link.has_value());
    std::array<std::uint8_t, 32> fp{};
    (void)(*link)->MakeOffer(fp);
    EXPECT_FALSE((*link)->AcceptAnswer(*da).has_value());
}

// ---- single-socket Direct P2P: TLS control + UDP-GCM media on ONE punched port, dual NAT, 2 % loss, 1380 B ------
TEST(R80Direct, SingleSocketTlsControlAndUdpGcmMediaOverDualNat) {
    DataDirSandbox sandbox("r80-single");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47980);
    ASSERT_TRUE(h.server->Start().has_value());
    SimInternet inet;
    inet.lossPerMille = 20;
    NatSide hostNat(inet, Ip(100, 101, 224, 50), false), clientNat(inet, Ip(177, 20, 30, 40), false);
    const Ipv4Endpoint stun{Ip(203, 0, 113, 10), 19302};
    auto mk = [&](NatSide& nat) {
        net::DirectLinkOptions o;
        o.io = &nat;
        o.probe = [&nat, stun] {
            net::NatProbeResult r;
            r.publicEndpoint = nat.StunMapping(stun);
            r.mapped = {r.publicEndpoint};
            r.mapping = net::NatMapping::EndpointIndependent;
            return r;
        };
        return o;
    };
    auto hl = net::DirectLink::Open(net::PunchRole::Host, mk(hostNat));
    auto cl = net::DirectLink::Open(net::PunchRole::Client, mk(clientNat));
    ASSERT_TRUE(hl.has_value() && cl.has_value());
    // Mode A exchange through the textual tokens.
    const auto offerTok = net::EncodeOfferToken((*hl)->MakeOffer(h.fp));
    auto offer = net::DecodeOfferToken(offerTok);
    ASSERT_TRUE(offer.has_value());
    auto answer = (*cl)->AcceptOffer(*offer);
    ASSERT_TRUE(answer.has_value());
    auto answer2 = net::DecodeAnswerToken(net::EncodeAnswerToken(*answer));
    ASSERT_TRUE(answer2.has_value());
    ASSERT_TRUE((*hl)->AcceptAnswer(*answer2).has_value());
    auto fh = std::async(std::launch::async, [&] { return (*hl)->Connect(6000); });
    const auto sc = (*cl)->Connect(6000);
    const auto sh = fh.get();
    ASSERT_TRUE(sc.has_value() && sh.has_value());
    EXPECT_EQ((*cl)->PayloadBudget(), 1380u);
    EXPECT_EQ((*hl)->PayloadBudget(), 1380u);

    host::StreamServer::DirectMediaOptions media;
    media.socketFactory = [link = *hl] { return link->OpenMediaSocket(); };
    media.payloadBudget = (*hl)->PayloadBudget();
    media.natType = "Cone NAT";
    ASSERT_TRUE(h.server->ServeDirectStream((*hl)->OpenControlStream(), "p2p:test", std::move(media)).has_value());

    {
        Peer p;
        p.directMedia = [link = *cl] { return link->OpenMediaSocket(); };
        p.directPort = (*cl)->Peer().port;
        p.udpHostAddress = Ipv4Endpoint{(*cl)->Peer().ip, 0}.ToString().substr(0, Ipv4Endpoint{(*cl)->Peer().ip, 0}.ToString().rfind(':'));
        ASSERT_TRUE(p.ConnectOver(h, "r80-single", (*cl)->OpenControlStream()));
        ASSERT_TRUE(p.ActivateUdp(h));
        ASSERT_TRUE(p.Launch());
        ASSERT_TRUE(WaitFor([&] { return p.delivered.load() >= 120; }, 12'000));
        const auto st = h.server->Stats();
        std::printf("[R80-SINGLE] delivered %d video (%d key), %d audio over ONE punched socket; budget %zu B; host sent %llu UDP-GCM datagrams; "
                    "NAT-loss dropped %d; transport state %d\n",
                    p.delivered.load(), p.keyDelivered.load(), p.audio.load(), st.udpPayloadBudget,
                    static_cast<unsigned long long>(st.udp.datagramsSent), inet.droppedLoss.load(),
                    static_cast<int>(st.transport));
        EXPECT_TRUE(st.directP2p);
        EXPECT_EQ(st.udpPayloadBudget, 1380u);
        EXPECT_EQ(st.transport, net::UdpTransportState::UdpActive);
        EXPECT_EQ(p.tcpVideo.load(), 0);
        EXPECT_GE(p.keyDelivered.load(), 1);
        EXPECT_GT(p.audio.load(), 20);
        EXPECT_GT(st.udp.videoFramesSent, 100u);
        ASSERT_TRUE(p.CloseGameAndDisconnect());
        EXPECT_TRUE(WaitFor([&] { return p.gotDisconnect.load() || p.closed.load(); }, 8000));
        p.Close(false);
    }
    EXPECT_TRUE(BackToListening(h, 12'000));
    h.server->Stop();  // joins the session thread before the simulated network (declared after the host) is destroyed
    (*cl)->Close();
    (*hl)->Close();
}


// ---- Mode B: the Worker's semantics on a localhost mock (never the internet) ---------------------------------

TEST(R80Rendezvous, OneClickExchangeThenConnectedSessionAndCleanClose) {
    DataDirSandbox sandbox("r80-rdv");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    MockRendezvous rdv;
    CoordHost h(47981);
    ASSERT_TRUE(h.server->Start().has_value());
    SimInternet inet;
    inet.lossPerMille = 10;
    NatSide hostNat(inet, Ip(100, 101, 224, 50), false), clientNat(inet, Ip(177, 20, 30, 40), false);
    const Ipv4Endpoint stun{Ip(203, 0, 113, 10), 19302};
    auto mk = [&](NatSide& nat) {
        net::DirectLinkOptions o;
        o.io = &nat;
        o.probe = [&nat, stun] {
            net::NatProbeResult r;
            r.publicEndpoint = nat.StunMapping(stun);
            r.mapping = net::NatMapping::EndpointIndependent;
            return r;
        };
        return o;
    };
    auto hl = net::DirectLink::Open(net::PunchRole::Host, mk(hostNat));
    auto cl = net::DirectLink::Open(net::PunchRole::Client, mk(clientNat));
    ASSERT_TRUE(hl.has_value() && cl.has_value());

    net::RendezvousClient hostRdv(rdv.Url()), clientRdv(rdv.Url());
    const std::string room = net::RendezvousClient::NewRoomCode();
    ASSERT_TRUE(net::RendezvousClient::ValidRoom(room)) << room;
    EXPECT_FALSE(net::RendezvousClient::ValidRoom("../etc"));
    EXPECT_FALSE(clientRdv.GetOffer(room).has_value());  // nothing yet
    ASSERT_TRUE(hostRdv.PutOffer(room, net::EncodeOfferToken((*hl)->MakeOffer(h.fp))).has_value());
    EXPECT_FALSE(hostRdv.PutOffer(room, "garbage").has_value());  // the Worker refuses non-tokens
    // The Client: one click = fetch offer, answer, connect.
    auto wait = std::async(std::launch::async, [&] { return hostRdv.WaitAnswer(room, 8000); });
    auto offerTxt = clientRdv.GetOffer(room);
    ASSERT_TRUE(offerTxt.has_value()) << offerTxt.error().Describe();
    auto offer = net::DecodeOfferToken(*offerTxt);
    ASSERT_TRUE(offer.has_value());
    auto answer = (*cl)->AcceptOffer(*offer);
    ASSERT_TRUE(answer.has_value());
    ASSERT_TRUE(clientRdv.PutAnswer(room, net::EncodeAnswerToken(*answer)).has_value());
    auto answerTxt = wait.get();
    ASSERT_TRUE(answerTxt.has_value()) << answerTxt.error().Describe();
    auto ans = net::DecodeAnswerToken(*answerTxt);
    ASSERT_TRUE(ans.has_value());
    ASSERT_TRUE((*hl)->AcceptAnswer(*ans).has_value());
    hostRdv.Delete(room);
    EXPECT_FALSE(clientRdv.GetOffer(room).has_value());  // room is gone
    EXPECT_GE(rdv.puts.load(), 3);

    auto fh = std::async(std::launch::async, [&] { return (*hl)->Connect(6000); });
    ASSERT_TRUE((*cl)->Connect(6000).has_value());
    ASSERT_TRUE(fh.get().has_value());
    host::StreamServer::DirectMediaOptions media;
    media.socketFactory = [link = *hl] { return link->OpenMediaSocket(); };
    media.payloadBudget = (*hl)->PayloadBudget();
    ASSERT_TRUE(h.server->ServeDirectStream((*hl)->OpenControlStream(), "p2p:rdv", std::move(media)).has_value());
    {
        Peer p;
        p.directMedia = [link = *cl] { return link->OpenMediaSocket(); };
        p.directPort = (*cl)->Peer().port;
        p.udpHostAddress = "100.64.100.50";
        ASSERT_TRUE(p.ConnectOver(h, "r80-rdv", (*cl)->OpenControlStream()));
        ASSERT_TRUE(p.ActivateUdp(h));
        ASSERT_TRUE(p.Launch());
        ASSERT_TRUE(WaitFor([&] { return p.delivered.load() >= 40; }, 10'000));
        ASSERT_TRUE(p.CloseGameAndDisconnect());
        EXPECT_TRUE(WaitFor([&] { return p.gotDisconnect.load() || p.closed.load(); }, 8000));
        p.Close(false);
    }
    EXPECT_TRUE(BackToListening(h, 12'000));
    h.server->Stop();  // joins the session thread before the simulated network (declared after the host) is destroyed
    (*cl)->Close();
    (*hl)->Close();
}

// ---- NAT keepalive while waiting (Mode A can take minutes) -------------------------------------------------------
TEST(R80Direct, IdleStunKeepaliveRefreshesTheMappingWhileWaitingAndStopsOnConnect) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    SOCKET mock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(::bind(mock, reinterpret_cast<sockaddr*>(&a), sizeof(a)), 0);
    int len = sizeof(a);
    ::getsockname(mock, reinterpret_cast<sockaddr*>(&a), &len);
    net::DirectLinkOptions o;
    o.probe = [] {
        net::NatProbeResult r;
        r.publicEndpoint = Ipv4Endpoint{Ip(203, 0, 113, 7), 40000};
        r.mapping = net::NatMapping::EndpointIndependent;
        return r;
    };
    o.keepaliveTargets = {Ipv4Endpoint{Ip(127, 0, 0, 1), ntohs(a.sin_port)}};
    o.idleKeepaliveMs = 60;
    auto link = net::DirectLink::Open(net::PunchRole::Host, o);
    ASSERT_TRUE(link.has_value()) << link.error().Describe();
    int got = 0;
    const auto until = NowUs() + 2'000'000;
    while (NowUs() < until && got < 3) {
        fd_set rs;
        FD_ZERO(&rs);
        FD_SET(mock, &rs);
        timeval tv{0, 100'000};
        if (::select(0, &rs, nullptr, nullptr, &tv) > 0) {
            std::uint8_t buf[256];
            const int n = ::recv(mock, reinterpret_cast<char*>(buf), sizeof(buf), 0);
            if (n == 20 && buf[0] == 0x00 && buf[1] == 0x01 && buf[4] == 0x21 && buf[5] == 0x12) ++got;  // STUN Binding Request + magic cookie
        }
    }
    EXPECT_GE(got, 3);
    EXPECT_GE((*link)->IdleKeepalivesSent(), 3u);
    (*link)->Close();
    const auto sent = (*link)->IdleKeepalivesSent();
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ((*link)->IdleKeepalivesSent(), sent);  // stopped for good
    ::closesocket(mock);
}

// ---- abrupt peer drop: the Host returns to listening on its own, nothing hangs ----------------------------------------
TEST(R80Direct, AbruptClientDropWithoutDisconnectReturnsHostToListening) {
    DataDirSandbox sandbox("r80-drop");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47982);
    ASSERT_TRUE(h.server->Start().has_value());
    SimInternet inet;
    NatSide hostNat(inet, Ip(100, 101, 224, 50), false), clientNat(inet, Ip(177, 20, 30, 40), false);
    const Ipv4Endpoint stun{Ip(203, 0, 113, 10), 19302};
    auto mk = [&](NatSide& nat) {
        net::DirectLinkOptions o;
        o.io = &nat;
        o.probe = [&nat, stun] {
            net::NatProbeResult r;
            r.publicEndpoint = nat.StunMapping(stun);
            r.mapping = net::NatMapping::EndpointIndependent;
            return r;
        };
        return o;
    };
    auto hl = net::DirectLink::Open(net::PunchRole::Host, mk(hostNat));
    auto cl = net::DirectLink::Open(net::PunchRole::Client, mk(clientNat));
    ASSERT_TRUE(hl.has_value() && cl.has_value());
    auto answer = (*cl)->AcceptOffer(*net::DecodeOfferToken(net::EncodeOfferToken((*hl)->MakeOffer(h.fp))));
    ASSERT_TRUE(answer.has_value());
    ASSERT_TRUE((*hl)->AcceptAnswer(*answer).has_value());
    auto fh = std::async(std::launch::async, [&] { return (*hl)->Connect(6000); });
    ASSERT_TRUE((*cl)->Connect(6000).has_value());
    ASSERT_TRUE(fh.get().has_value());
    host::StreamServer::DirectMediaOptions media;
    media.socketFactory = [link = *hl] { return link->OpenMediaSocket(); };
    media.payloadBudget = (*hl)->PayloadBudget();
    ASSERT_TRUE(h.server->ServeDirectStream((*hl)->OpenControlStream(), "p2p:drop", std::move(media)).has_value());
    {
        Peer p;
        p.directMedia = [link = *cl] { return link->OpenMediaSocket(); };
        p.directPort = (*cl)->Peer().port;
        p.udpHostAddress = "100.64.100.50";
        ASSERT_TRUE(p.ConnectOver(h, "r80-drop", (*cl)->OpenControlStream()));
        ASSERT_TRUE(p.ActivateUdp(h));
        ASSERT_TRUE(p.Launch());
        ASSERT_TRUE(WaitFor([&] { return p.delivered.load() >= 20; }, 8000));
        p.Close(false);  // the client process "dies": no Disconnect, streams torn down
    }
    (*cl)->Close();  // its socket and keepalives vanish too
    const auto t0 = NowUs();
    EXPECT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Listening; }, 25'000));
    std::printf("[R80-DROP] host back to listening %.1f s after the abrupt drop\n", static_cast<double>(NowUs() - t0) / 1e6);
    h.server->Stop();
    (*hl)->Close();
}

}  // namespace orbit
