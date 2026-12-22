// R8.0 Stage 1: STUN, NAT classification, hole punching, keepalive and the Direct-P2P MTU probe.
// 100 % offline: mock STUN servers on 127.0.0.1 and an in-memory dual-CGNAT simulation. Never touches the internet.
#include <gtest/gtest.h>
#include <winsock2.h>
#include <ws2tcpip.h>

#include <condition_variable>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "core/Clock.h"
#include "network/Socket.h"
#include "network/StunClient.h"
#include "network/UdpHolePuncher.h"
#include "network/UdpTransport.h"
#include "NatSim.h"

namespace orbit {
using namespace std::chrono_literals;
using net::Ipv4Endpoint;
using testing::Ip;
using testing::NatSide;
using testing::SimInternet;

namespace {

net::PunchNonce Nonce(std::uint8_t seed) {
    net::PunchNonce n{};
    for (std::size_t i = 0; i < n.size(); ++i) n[i] = static_cast<std::uint8_t>(seed * 31 + i);
    return n;
}

const Ipv4Endpoint kStunA{Ip(203, 0, 113, 10), 19302}, kStunB{Ip(198, 51, 100, 20), 3478};

// Answers the peer's punch-family datagrams until stopped (stands in for the other side's session loop).
void Responder(net::DatagramIo& io, const net::PunchNonce& n, net::PunchRole self, std::stop_token st) {
    while (!st.stop_requested()) {
        if (auto d = io.Recv(10)) (void)net::RespondToPunchFamily(io, *d, n, self);
    }
}

// ---- real loopback mock STUN server -------------------------------------------------------------------------
struct MockStunServer {
    SOCKET s = INVALID_SOCKET;
    std::uint16_t port = 0;
    int portSkew = 0;  // != 0: report a different mapped port (emulates a symmetric NAT)
    std::jthread th;
    explicit MockStunServer(int skew = 0) : portSkew(skew) {
        s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        int l = sizeof(a);
        ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &l);
        port = ntohs(a.sin_port);
        th = std::jthread([this](std::stop_token st) {
            net::SocketDatagramIo io(s);
            while (!st.stop_requested()) {
                auto d = io.Recv(20);
                if (!d || d->bytes.size() != 20) continue;
                net::StunTxId tx;
                std::copy(d->bytes.begin() + 8, d->bytes.begin() + 20, tx.begin());
                Ipv4Endpoint mapped = d->from;
                mapped.port = static_cast<std::uint16_t>(mapped.port + portSkew);
                (void)io.Send(d->from, net::BuildStunBindingResponse(tx, mapped), false);
            }
        });
    }
    ~MockStunServer() {
        th.request_stop();
        th.join();
        ::closesocket(s);
    }
};

SOCKET BoundLoopbackUdp(std::uint16_t* portOut) {
    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    int l = sizeof(a);
    ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &l);
    if (portOut) *portOut = ntohs(a.sin_port);
    return s;
}

}  // namespace

// ---- STUN wire format ---------------------------------------------------------------------------------------

TEST(R80Stun, BindingRequestAndResponseRoundTrip) {
    net::StunTxId tx{};
    for (std::size_t i = 0; i < tx.size(); ++i) tx[i] = static_cast<std::uint8_t>(i + 1);
    const auto req = net::BuildStunBindingRequest(tx);
    ASSERT_EQ(req.size(), 20u);
    EXPECT_EQ(req[0], 0x00);
    EXPECT_EQ(req[1], 0x01);
    EXPECT_EQ(req[4], 0x21);  // magic cookie 0x2112A442
    EXPECT_EQ(req[7], 0x42);
    const Ipv4Endpoint pub{Ip(177, 45, 10, 200), 51234};
    for (bool xorMapped : {true, false}) {
        const auto r = net::ParseStunBindingResponse(net::BuildStunBindingResponse(tx, pub, xorMapped), tx);
        ASSERT_TRUE(r.has_value()) << r.error().message;
        EXPECT_EQ(*r, pub);
    }
    EXPECT_EQ(pub.ToString(), "177.45.10.200:51234");
    EXPECT_EQ(Ipv4Endpoint::Parse("177.45.10.200:51234"), pub);
    EXPECT_FALSE(Ipv4Endpoint::Parse("177.45.10.200:0").has_value());
    EXPECT_FALSE(Ipv4Endpoint::Parse("host:80").has_value());
}

TEST(R80Stun, MalformedTruncatedAndForeignResponsesAreRejected) {
    net::StunTxId tx{}, other{};
    other[0] = 9;
    const auto good = net::BuildStunBindingResponse(tx, {Ip(1, 2, 3, 4), 5});
    EXPECT_FALSE(net::ParseStunBindingResponse(good, other).has_value());  // wrong transaction id
    for (std::size_t cut : {0u, 10u, 19u, 25u, 31u}) {
        EXPECT_FALSE(net::ParseStunBindingResponse(std::span(good).first(cut), tx).has_value()) << cut;
    }
    auto badCookie = good;
    badCookie[5] ^= 0xFF;
    EXPECT_FALSE(net::ParseStunBindingResponse(badCookie, tx).has_value());
    auto badType = good;
    badType[1] = 0x11;  // error response
    EXPECT_FALSE(net::ParseStunBindingResponse(badType, tx).has_value());
    auto overrun = good;
    overrun[22] = 0x00;
    overrun[23] = 0x40;  // attribute claims 64 bytes
    EXPECT_FALSE(net::ParseStunBindingResponse(overrun, tx).has_value());
    auto lenMismatch = good;
    lenMismatch[3] = 16;
    EXPECT_FALSE(net::ParseStunBindingResponse(lenMismatch, tx).has_value());
}

TEST(R80Stun, NatMappingClassification) {
    const Ipv4Endpoint a{Ip(177, 1, 1, 1), 40000}, b{Ip(177, 1, 1, 1), 40007};
    EXPECT_EQ(net::ClassifyNatMapping(std::vector{a, a}), net::NatMapping::EndpointIndependent);
    EXPECT_EQ(net::ClassifyNatMapping(std::vector{a, b}), net::NatMapping::EndpointDependent);
    EXPECT_EQ(net::ClassifyNatMapping(std::vector{a}), net::NatMapping::Unknown);
    EXPECT_EQ(net::ClassifyNatMapping({}), net::NatMapping::Unknown);
    EXPECT_EQ(net::DefaultStunServers().size(), 2u);
}

// Real sockets on 127.0.0.1: two mock STUN servers answer over the SAME client socket.
TEST(R80Stun, ProbeOverSameSocketAgainstLocalMockServers) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    {
        MockStunServer s1, s2;
        std::uint16_t local = 0;
        SOCKET c = BoundLoopbackUdp(&local);
        const std::vector<net::StunServer> servers{{"127.0.0.1", s1.port}, {"127.0.0.1", s2.port}};
        const auto r = net::ProbeNatOverSocket(c, servers, 1000);
        EXPECT_TRUE(r.error.empty()) << r.error;
        ASSERT_EQ(r.mapped.size(), 2u);
        EXPECT_EQ(r.publicEndpoint, (Ipv4Endpoint{Ip(127, 0, 0, 1), local}));
        EXPECT_EQ(r.mapping, net::NatMapping::EndpointIndependent);
        ::closesocket(c);
    }
    {
        MockStunServer s1, s2(+3);  // second server sees another port: symmetric NAT
        SOCKET c = BoundLoopbackUdp(nullptr);
        const std::vector<net::StunServer> servers{{"127.0.0.1", s1.port}, {"127.0.0.1", s2.port}};
        EXPECT_EQ(net::ProbeNatOverSocket(c, servers, 1000).mapping, net::NatMapping::EndpointDependent);
        ::closesocket(c);
    }
    {
        SOCKET c = BoundLoopbackUdp(nullptr);
        std::uint16_t deadPort = 0;
        SOCKET dead = BoundLoopbackUdp(&deadPort);  // bound, never answers
        const std::vector<net::StunServer> servers{{"127.0.0.1", deadPort}};
        const auto t0 = NowUs();
        const auto r = net::ProbeNatOverSocket(c, servers, 300);
        EXPECT_FALSE(r.error.empty());
        EXPECT_EQ(r.mapping, net::NatMapping::Unknown);
        EXPECT_LT(NowUs() - t0, 800'000);  // bounded
        ::closesocket(dead);
        ::closesocket(c);
    }
}

// ---- hole punching ------------------------------------------------------------------------------------------

TEST(R80Punch, PacketsAreAuthenticatedAndScannersIgnored) {
    const auto n = Nonce(1);
    const auto p = net::BuildPunchPacket(n, net::PunchType::Punch, net::PunchRole::Host, 7);
    ASSERT_EQ(p.size(), net::kPunchHeaderSize);
    const auto ok = net::ParsePunchPacket(n, p);
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(ok->type, net::PunchType::Punch);
    EXPECT_EQ(ok->value, 7);
    EXPECT_FALSE(net::ParsePunchPacket(Nonce(2), p).has_value());  // other session / scanner guessing
    auto tampered = p;
    tampered[6] ^= 1;
    EXPECT_FALSE(net::ParsePunchPacket(n, tampered).has_value());
    EXPECT_FALSE(net::ParsePunchPacket(n, std::vector<std::uint8_t>(64, 0)).has_value());
    EXPECT_FALSE(net::ParsePunchPacket(n, std::span(p).first(20)).has_value());
}

// Both PCs behind cone NATs with strict filtering (the measured Host CGNAT + Client NAT): first packets die at the
// remote NAT until both outbound mappings exist, then the simultaneous punch completes in both directions.
TEST(R80Punch, SimultaneousPunchThroughDualConeNat) {
    SimInternet inet;
    NatSide host(inet, Ip(100, 101, 224, 50), false), client(inet, Ip(177, 20, 30, 40), false);
    const auto hostPub = host.StunMapping(kStunA);
    ASSERT_EQ(host.StunMapping(kStunB), hostPub);  // endpoint-independent
    const auto clientPub = client.StunMapping(kStunA);
    const auto n = Nonce(3);
    // The LAN candidate is unreachable across the internet: the race must still lock onto the public one.
    const std::vector<Ipv4Endpoint> toClient{{Ip(192, 168, 0, 12), 50000}, clientPub}, toHost{{Ip(192, 168, 1, 5), 50000}, hostPub};
    auto fh = std::async(std::launch::async, [&] { return net::PunchHole(host, toClient, n, net::PunchRole::Host, 3000); });
    std::this_thread::sleep_for(120ms);  // the two sides never start at exactly the same moment
    auto fc = std::async(std::launch::async, [&] { return net::PunchHole(client, toHost, n, net::PunchRole::Client, 3000); });
    const auto rh = fh.get(), rc = fc.get();
    ASSERT_TRUE(rh.has_value()) << rh.error().message;
    ASSERT_TRUE(rc.has_value()) << rc.error().message;
    EXPECT_EQ(rh->peer, clientPub);
    EXPECT_EQ(rc->peer, hostPub);
    EXPECT_GT(host.filtered.load() + client.filtered.load(), 0);  // early punches were really dropped by a NAT
    EXPECT_LT(std::max(rh->elapsedUs, rc->elapsedUs), 1'500'000);
}

// Symmetric NAT on both sides: the predicted port is wrong, the punch must give up within its bound (no hang).
TEST(R80Punch, DualSymmetricNatFailsWithinTimeout) {
    SimInternet inet;
    NatSide host(inet, Ip(100, 64, 0, 1), true), client(inet, Ip(177, 0, 0, 1), true);
    const auto hostPub = host.StunMapping(kStunA), clientPub = client.StunMapping(kStunA);
    EXPECT_NE(host.StunMapping(kStunB), hostPub);
    const auto n = Nonce(4);
    const auto t0 = NowUs();
    auto fh = std::async(std::launch::async, [&] { return net::PunchHole(host, std::vector{clientPub}, n, net::PunchRole::Host, 800); });
    auto rc = net::PunchHole(client, std::vector{hostPub}, n, net::PunchRole::Client, 800);
    const auto rh = fh.get();
    EXPECT_FALSE(rh.has_value());
    EXPECT_FALSE(rc.has_value());
    EXPECT_EQ(rc.error().code, ErrorCode::Timeout);
    EXPECT_LT(NowUs() - t0, 1'500'000);
}

TEST(R80Punch, CancellationStopsPromptly) {
    SimInternet inet;
    NatSide a(inet, Ip(100, 64, 0, 2), false);
    std::stop_source ss;
    auto f = std::async(std::launch::async, [&] {
        return net::PunchHole(a, std::vector{Ipv4Endpoint{Ip(10, 9, 9, 9), 1}}, Nonce(5), net::PunchRole::Host, 10'000, ss.get_token());
    });
    std::this_thread::sleep_for(100ms);
    const auto t0 = NowUs();
    ss.request_stop();
    const auto r = f.get();
    EXPECT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, ErrorCode::Cancelled);
    EXPECT_LT(NowUs() - t0, 300'000);
}

TEST(R80Punch, KeepaliveRefreshesPinholeAndStopsCleanly) {
    SimInternet inet;
    NatSide a(inet, Ip(100, 64, 0, 3), false);
    net::NatKeepalive ka;
    ka.Start(a, {kStunA}, Nonce(6), net::PunchRole::Host, 40);
    std::this_thread::sleep_for(260ms);
    ka.Stop();
    const auto sent = ka.Sent();
    EXPECT_GE(sent, 4u);
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(ka.Sent(), sent);  // really stopped
}

// ---- MTU probe ----------------------------------------------------------------------------------------------

TEST(R80Mtu, DirectPathUpgradesTo1380AndBottleneckStaysAt1164) {
    EXPECT_EQ(net::kSafeUdpPayload, 1164u);
    for (bool bottleneck : {false, true}) {
        SimInternet inet;
        // Tailscale-like 1280 B MTU: 1280 - 28 (IPv4 + UDP) = 1252 B of UDP payload.
        if (bottleneck) inet.maxDatagram = 1280 - 28;
        NatSide host(inet, Ip(100, 101, 224, 60), false), client(inet, Ip(177, 1, 2, 3), false);
        const auto hostPub = host.StunMapping(kStunA), clientPub = client.StunMapping(kStunA);
        const auto n = Nonce(7);
        auto fh = std::async(std::launch::async, [&] { return net::PunchHole(host, std::vector{clientPub}, n, net::PunchRole::Host, 3000); });
        const auto rc = net::PunchHole(client, std::vector{hostPub}, n, net::PunchRole::Client, 3000);
        ASSERT_TRUE(rc.has_value());
        ASSERT_TRUE(fh.get().has_value());
        std::jthread responder([&](std::stop_token st) { Responder(host, n, net::PunchRole::Host, st); });
        const auto t0 = NowUs();
        const auto budget = net::ProbeDirectMtu(client, rc->peer, n, net::PunchRole::Client, 300);
        const auto took = NowUs() - t0;
        EXPECT_EQ(budget, bottleneck ? net::kSafeUdpPayload : net::kDirectUdpPayload) << "bottleneck=" << bottleneck;
        EXPECT_LT(took, 450'000);  // never stalls the session
        if (bottleneck) EXPECT_GT(inet.droppedTooBig.load(), 0);
    }
}

// Real UDP sockets on loopback (no NAT): punch + MTU probe end to end over SocketDatagramIo with DF set.
TEST(R80Mtu, RealLoopbackSocketsPunchAndProbe) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    std::uint16_t ph = 0, pc = 0;
    SOCKET sh = BoundLoopbackUdp(&ph), sc = BoundLoopbackUdp(&pc);
    {
        net::SocketDatagramIo ioh(sh), ioc(sc);
        const auto n = Nonce(8);
        auto fh = std::async(std::launch::async, [&] {
            return net::PunchHole(ioh, std::vector{Ipv4Endpoint{Ip(127, 0, 0, 1), pc}}, n, net::PunchRole::Host, 3000);
        });
        const auto rc = net::PunchHole(ioc, std::vector{Ipv4Endpoint{Ip(127, 0, 0, 1), ph}}, n, net::PunchRole::Client, 3000);
        ASSERT_TRUE(rc.has_value()) << rc.error().message;
        ASSERT_TRUE(fh.get().has_value());
        std::jthread responder([&](std::stop_token st) { Responder(ioh, n, net::PunchRole::Host, st); });
        EXPECT_EQ(net::ProbeDirectMtu(ioc, rc->peer, n, net::PunchRole::Client, 300), net::kDirectUdpPayload);
    }
    ::closesocket(sh);
    ::closesocket(sc);
}

// The 1380 B budget cuts fragments per frame by ~16 % and every fragment still fits the Direct-P2P datagram.
TEST(R80Mtu, DirectBudgetCutsFragmentsPerFrame) {
    const std::vector<std::uint8_t> hdr(25, 1), idr(60000, 7);
    const auto safe = net::udp::FragmentVideo(1, true, hdr, idr);
    const auto direct = net::udp::FragmentVideo(1, true, hdr, idr, net::udp::kMaxDirectVideoFragData);
    ASSERT_TRUE(safe.has_value() && direct.has_value());
    for (const auto& f : *direct) EXPECT_LE(f.size(), net::udp::kMaxDirectPlaintext);
    for (const auto& f : *safe) EXPECT_LE(f.size(), net::udp::kMaxPlaintext);
    EXPECT_EQ(net::udp::kMaxDirectDatagram, 1416u);
    EXPECT_LE(net::udp::kMaxDirectDatagram + 28, 1480u);  // measured internet path MTU on both PCs
    std::printf("[R80-MTU] 60 KB IDR: %zu fragments at 1164 B, %zu at 1380 B\n", safe->size(), direct->size());
    EXPECT_LE(direct->size() * 100, safe->size() * 86);
    EXPECT_EQ(net::udp::FragmentVideo(1, false, hdr, idr, 5000)->size(), safe->size());  // out-of-range budget -> safe default
}

}  // namespace orbit
