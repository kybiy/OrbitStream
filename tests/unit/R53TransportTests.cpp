// R5.3 Stage 2: experimental encrypted UDP media transport with TCP-TLS fallback.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <mutex>
#include <numeric>
#include <thread>
#include <vector>

#include "core/Clock.h"
#include "host/StreamServer.h"
#include "network/Handshake.h"
#include "network/Protocol.h"
#include "network/Socket.h"
#include "network/UdpTransport.h"
#include "security/Crypto.h"
#include "security/Tls.h"

namespace orbit {
namespace {

using namespace std::chrono_literals;
namespace udp = net::udp;

udp::Key TestKey(std::uint8_t seed) {
    udp::Key k{};
    for (std::size_t i = 0; i < k.size(); ++i) k[i] = static_cast<std::uint8_t>(seed + i * 7);
    return k;
}

std::vector<std::uint8_t> Bytes(std::size_t n, std::uint8_t seed) {
    std::vector<std::uint8_t> v(n);
    std::uint32_t x = seed * 2654435761u + 1;
    for (auto& b : v) {
        x = x * 1664525u + 1013904223u;
        b = static_cast<std::uint8_t>(x >> 24);
    }
    return v;
}

// ---- 1. AES-256-GCM ----------------------------------------------------------------------------
TEST(R53Crypto, Aes256GcmRoundTripAndTamperRejection) {
    const auto key = TestKey(1);
    auto c = udp::GcmCipher::Create(key);
    ASSERT_TRUE(c.has_value());
    const std::array<std::uint8_t, 12> nonce{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    const auto aad = Bytes(20, 3);
    const auto pt = Bytes(1000, 4);
    std::vector<std::uint8_t> sealed;
    ASSERT_TRUE((*c)->Seal(nonce, aad, pt, sealed).has_value());
    ASSERT_EQ(sealed.size(), pt.size() + udp::kTagSize);
    EXPECT_NE(std::vector<std::uint8_t>(sealed.begin(), sealed.begin() + 1000), pt);  // actually encrypted

    std::vector<std::uint8_t> out;
    ASSERT_TRUE((*c)->Open(nonce, aad, sealed, out).has_value());
    EXPECT_EQ(out, pt);

    auto badCt = sealed;
    badCt[10] ^= 0x01;
    EXPECT_FALSE((*c)->Open(nonce, aad, badCt, out).has_value());
    auto badTag = sealed;
    badTag.back() ^= 0x80;
    EXPECT_FALSE((*c)->Open(nonce, aad, badTag, out).has_value());
    auto badAad = aad;
    badAad[0] ^= 0x01;
    EXPECT_FALSE((*c)->Open(nonce, badAad, sealed, out).has_value());
    auto badNonce = nonce;
    badNonce[11] ^= 0x01;
    EXPECT_FALSE((*c)->Open(badNonce, aad, sealed, out).has_value());
    auto other = udp::GcmCipher::Create(TestKey(2));
    ASSERT_TRUE(other.has_value());
    EXPECT_FALSE((*other)->Open(nonce, aad, sealed, out).has_value());
    EXPECT_TRUE(out.empty());  // no partial plaintext is ever exposed
}

TEST(R53Crypto, SessionAuthenticatesHeaderAndRejectsReplays) {
    const auto key = TestKey(9);
    auto host = udp::CryptoSession::Create(key, 0xABCD1234u, udp::Direction::HostToClient);
    auto client = udp::CryptoSession::Create(key, 0xABCD1234u, udp::Direction::ClientToHost);
    auto stranger = udp::CryptoSession::Create(key, 0x11111111u, udp::Direction::ClientToHost);
    ASSERT_TRUE(host && client && stranger);

    std::vector<std::vector<std::uint8_t>> dgs;
    for (int i = 0; i < 200; ++i) {
        auto d = (*host)->Seal(udp::Channel::Audio, Bytes(300, static_cast<std::uint8_t>(i)));
        ASSERT_TRUE(d.has_value());
        ASSERT_LE(d->size(), udp::kMaxDatagram);
        dgs.push_back(*d);
    }
    EXPECT_FALSE((*host)->Seal(udp::Channel::Video, Bytes(udp::kMaxDirectPlaintext + 1, 1)).has_value());  // R8.0: hard cap = Direct-P2P budget; senders choose 1164 unless the MTU probe passed

    udp::OpenError err{};
    // In-window out-of-order is accepted exactly once.
    ASSERT_TRUE((*client)->Open(dgs[10], err).has_value());
    ASSERT_TRUE((*client)->Open(dgs[5], err).has_value());
    ASSERT_TRUE((*client)->Open(dgs[7], err).has_value());
    EXPECT_FALSE((*client)->Open(dgs[5], err).has_value());
    EXPECT_EQ(err, udp::OpenError::Duplicate);
    // Jump ahead by >128: older ones fall out of the window.
    ASSERT_TRUE((*client)->Open(dgs[199], err).has_value());
    EXPECT_FALSE((*client)->Open(dgs[20], err).has_value());  // 199 - 20 = 179 >= 128
    EXPECT_EQ(err, udp::OpenError::TooOld);
    ASSERT_TRUE((*client)->Open(dgs[150], err).has_value());  // 49 behind: still in window
    EXPECT_FALSE((*client)->Open(dgs[150], err).has_value());
    EXPECT_EQ(err, udp::OpenError::Duplicate);

    // Header tampering: channel byte is AAD -> auth failure; a different sessionId is rejected before decrypt.
    auto tampered = dgs[160];
    tampered[8] = static_cast<std::uint8_t>(udp::Channel::Video);
    EXPECT_FALSE((*client)->Open(tampered, err).has_value());
    EXPECT_EQ(err, udp::OpenError::AuthFailed);
    auto badTag = dgs[161];
    badTag.back() ^= 1;
    EXPECT_FALSE((*client)->Open(badTag, err).has_value());
    EXPECT_EQ(err, udp::OpenError::AuthFailed);
    // A failed authentication must NOT burn the sequence number: the genuine packet still opens.
    EXPECT_TRUE((*client)->Open(dgs[161], err).has_value());
    EXPECT_FALSE((*stranger)->Open(dgs[162], err).has_value());
    EXPECT_EQ(err, udp::OpenError::WrongSession);
    // Our own direction reflected back is refused.
    auto mine = (*client)->Seal(udp::Channel::Ping, Bytes(16, 1));
    ASSERT_TRUE(mine.has_value());
    EXPECT_FALSE((*client)->Open(*mine, err).has_value());
    EXPECT_EQ(err, udp::OpenError::WrongDirection);
    // Garbage
    EXPECT_FALSE((*client)->Open(Bytes(50, 3), err).has_value());
    EXPECT_EQ(err, udp::OpenError::Malformed);

    const auto st = (*client)->Stats();
    EXPECT_EQ(st.opened, 6u);  // 10, 5, 7, 199, 150, 161
    EXPECT_EQ(st.replayRejects, 3u);
    EXPECT_EQ(st.authFailures, 2u);
}

TEST(R53Crypto, ProtocolKeepsOldBoundariesAndValidatesUdpMessages) {
    EXPECT_FALSE(net::IsKnownType(24));
    EXPECT_FALSE(net::IsKnownType(63));
    EXPECT_TRUE(net::IsKnownType(64));
    EXPECT_TRUE(net::IsKnownType(65));
    EXPECT_TRUE(net::IsKnownType(68));   // R7.0 CodecCaps (only exchanged with peers that advertise kPrefFlagCodecCaps)
    EXPECT_FALSE(net::IsKnownType(69));  // R6.0 added 66/67 (gamepad, only sent to clients that advertise it)
    net::UdpOfferMsg o;
    o.sessionId = 77;
    o.port = 50000;
    o.key = TestKey(5);
    auto d = net::DecodeUdpOffer(net::Encode(o));
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(d->port, 50000);
    EXPECT_EQ(d->key, o.key);
    o.port = 0;
    EXPECT_FALSE(net::DecodeUdpOffer(net::Encode(o)).has_value());
    auto s = net::DecodeUdpStatus(net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Fallback, net::UdpFallbackReason::ProbeTimeout}));
    ASSERT_TRUE(s.has_value());
    EXPECT_EQ(s->reason, net::UdpFallbackReason::ProbeTimeout);
    EXPECT_FALSE(net::DecodeUdpStatus(std::vector<std::uint8_t>{9, 0}).has_value());
    EXPECT_EQ(net::ToString(net::UdpTransportState::UdpActive), "UDP-GCM");
    EXPECT_EQ(net::ToString(net::UdpTransportState::TcpFallback), "TCP-TLS (fallback)");
}

// ---- 3. fragmentation / reassembly --------------------------------------------------------------
struct TestFrame {
    std::uint32_t id;
    bool key;
    std::vector<std::uint8_t> header, bits;
    std::vector<std::uint8_t> Payload() const {
        auto p = header;
        p.insert(p.end(), bits.begin(), bits.end());
        return p;
    }
};

TEST(R53Reassembly, FragmentsFitMtuAndReassembleUnderReorder) {
    auto host = udp::CryptoSession::Create(TestKey(3), 1, udp::Direction::HostToClient);
    ASSERT_TRUE(host.has_value());
    const TestFrame f{1, true, Bytes(net::VideoFrameHeaderMsg::kSize, 1), Bytes(200'000, 2)};
    auto frags = udp::FragmentVideo(f.id, f.key, f.header, f.bits);
    ASSERT_TRUE(frags.has_value());
    EXPECT_EQ(frags->size(), (f.header.size() + f.bits.size() + udp::kMaxVideoFragData - 1) / udp::kMaxVideoFragData);
    for (const auto& fr : *frags) {
        auto dg = (*host)->Seal(udp::Channel::Video, fr);
        ASSERT_TRUE(dg.has_value());
        EXPECT_LE(dg->size(), udp::kMaxDatagram);
    }
    auto shuffled = *frags;
    std::uint32_t x = 7;
    for (std::size_t i = shuffled.size() - 1; i > 0; --i) {
        x = x * 1664525u + 1013904223u;
        std::swap(shuffled[i], shuffled[(x >> 8) % (i + 1)]);
    }
    udp::FrameReassembler r;
    udp::ReassemblyOutput out;
    for (const auto& fr : shuffled) r.Add(fr, 1'000'000, out);
    r.Add(shuffled.front(), 1'000'000, out);  // duplicate after completion: ignored (late)
    ASSERT_EQ(out.frames.size(), 1u);
    EXPECT_EQ(out.frames[0].payload, f.Payload());
    EXPECT_TRUE(out.frames[0].keyframe);
    EXPECT_EQ(out.lostFrames, 0u);
    EXPECT_EQ(r.BufferedBytes(), 0u);
}

TEST(R53Reassembly, LossDropsBrokenChainRequestsIdrAndNeverDeliversCorruptFrames) {
    std::vector<TestFrame> frames;
    for (std::uint32_t id = 1; id <= 12; ++id) {
        const bool key = id == 1 || id == 8;
        frames.push_back({id, key, Bytes(net::VideoFrameHeaderMsg::kSize, static_cast<std::uint8_t>(id)),
                          Bytes(key ? 60'000 : 9'000, static_cast<std::uint8_t>(id + 100))});
    }
    udp::FrameReassembler r;
    udp::ReassemblyOutput out;
    std::int64_t t = 1'000'000;
    std::uint32_t x = 99;
    for (const auto& f : frames) {
        auto frags = *udp::FragmentVideo(f.id, f.key, f.header, f.bits);
        // Local reorder inside each frame (swap neighbours) and lose fragment 3 of frame 4.
        for (std::size_t i = 0; i + 1 < frags.size(); i += 2) std::swap(frags[i], frags[i + 1]);
        for (std::size_t i = 0; i < frags.size(); ++i) {
            if (f.id == 4 && i == 3) continue;
            x = x * 1664525u + 1013904223u;
            r.Add(frags[i], t + static_cast<std::int64_t>((x >> 8) % 2000), out);
        }
        t += 16'667;
        r.Poll(t, out);
    }
    r.Poll(t + 1'000'000, out);
    std::vector<std::uint32_t> delivered;
    for (const auto& d : out.frames) {
        delivered.push_back(d.frameId);
        const auto& orig = frames[d.frameId - 1];
        ASSERT_EQ(d.payload, orig.Payload()) << "corrupt frame " << d.frameId;
    }
    // 1..3 intact, 4 lost, 5..7 (P-frames of the broken chain) dropped, IDR 8 restores, 9..12 follow.
    EXPECT_EQ(delivered, (std::vector<std::uint32_t>{1, 2, 3, 8, 9, 10, 11, 12}));
    EXPECT_EQ(out.lostFrames, 1u);
    EXPECT_TRUE(out.needKeyframe);
    EXPECT_EQ(r.Stats().droppedBrokenChain, 3u);
    EXPECT_EQ(r.BufferedBytes(), 0u);
}

TEST(R53Reassembly, MemoryAndAgeLimitsBoundIncompleteFrames) {
    udp::ReassemblyLimits lim;
    lim.maxFramesInFlight = 4;
    lim.maxBufferedBytes = 64 * 1024;
    lim.maxAgeUs = 100'000;
    udp::FrameReassembler r(lim);
    udp::ReassemblyOutput out;
    // 50 frames that each miss their last fragment: nothing may ever be delivered and memory stays bounded.
    for (std::uint32_t id = 1; id <= 50; ++id) {
        auto frags = *udp::FragmentVideo(id, false, Bytes(25, 1), Bytes(30'000, static_cast<std::uint8_t>(id)));
        for (std::size_t i = 0; i + 1 < frags.size(); ++i) r.Add(frags[i], 1'000'000 + id * 1000, out);
        EXPECT_LE(r.PendingFrames(), lim.maxFramesInFlight + 1);
        EXPECT_LE(r.BufferedBytes(), lim.maxBufferedBytes + 30'000);
    }
    r.Poll(5'000'000, out);
    EXPECT_TRUE(out.frames.empty());
    EXPECT_EQ(r.PendingFrames(), 0u);
    EXPECT_EQ(r.BufferedBytes(), 0u);
    // Malformed fragments are counted and ignored.
    std::vector<std::uint8_t> bad(20, 0);
    bad[6] = 1;  // count = 1
    bad[4] = 5;  // index 5 >= count
    r.Add(bad, 6'000'000, out);
    EXPECT_GE(r.Stats().malformed, 1u);
}

// ---- 4/5. end-to-end over loopback TLS + UDP ----------------------------------------------------
struct TestHost {
    std::shared_ptr<security::TlsIdentity> id;
    std::array<std::uint8_t, 32> fp{};
    security::SessionCode code;
    HostConfig cfg;
    std::unique_ptr<host::StreamServer> server;
    std::atomic<int> keyRequests{0};
    explicit TestHost(std::uint16_t port) : code(*security::SessionCode::Generate()) {
        auto ident = security::TlsIdentity::CreateSelfSigned();
        id = *ident;
        fp = id->FingerprintBytes();
        cfg.bindAddress = "127.0.0.1";
        cfg.port = port;
        cfg.useTls = true;
        cfg.requireConsentPrompt = false;
        host::StreamServerCallbacks cb;
        cb.onKeyframeRequested = [this] { ++keyRequests; };
        server = std::make_unique<host::StreamServer>(cfg, code, cb);
        server->SetTlsIdentity(id);
        net::StreamConfigMsg sc;
        sc.codec = 1;
        sc.width = 1280;
        sc.height = 720;
        sc.fps = 60;
        sc.bitrateKbps = 8000;
        server->SetStreamConfig(sc);
    }
    ~TestHost() { server->Stop(); }
};

// Minimal test client: TLS control channel with a receive thread that records media arriving over TCP.
struct TestClient {
    std::unique_ptr<net::MessageChannel> ch;
    std::jthread rx;
    std::mutex mu;
    std::optional<net::UdpOfferMsg> offer;
    std::vector<net::UdpStatusMsg> statuses;
    std::vector<std::vector<std::uint8_t>> tcpVideo, tcpAudio;
    std::atomic<bool> closed{false};

    bool Connect(TestHost& h, const std::string& name) {
        auto raw = net::TcpSocket::Connect("127.0.0.1", h.cfg.port, 3000, false);
        if (!raw) return false;
        auto tls = security::TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)), h.fp, 5000);
        if (!tls) return false;
        ch = std::make_unique<net::MessageChannel>(std::move(*tls));
        if (!net::RunClientHandshake(*ch, h.code, name, 5000, 5000)) return false;
        rx = std::jthread([this](std::stop_token st) {
            while (!st.stop_requested()) {
                auto m = ch->Receive(50);
                if (!m) {
                    closed = true;
                    return;
                }
                if (!*m) continue;
                std::lock_guard lock(mu);
                switch ((*m)->header.type) {
                    case net::MessageType::UdpOffer:
                        if (auto o = net::DecodeUdpOffer((*m)->payload)) offer = *o;
                        break;
                    case net::MessageType::UdpStatus:
                        if (auto s = net::DecodeUdpStatus((*m)->payload)) statuses.push_back(*s);
                        break;
                    case net::MessageType::VideoFrame: tcpVideo.push_back((*m)->payload); break;
                    case net::MessageType::AudioFrame: tcpAudio.push_back((*m)->payload); break;
                    case net::MessageType::Ping: (void)ch->Send(net::MessageType::Pong, (*m)->payload); break;
                    case net::MessageType::Disconnect: closed = true; return;
                    default: break;
                }
            }
        });
        return true;
    }
    void SendPrefs(bool udpMedia) {
        net::ClientPreferencesMsg p;
        p.preferredCodec = 1;
        if (udpMedia) p.flags |= net::kPrefFlagUdpMedia;
        (void)ch->Send(net::MessageType::ClientPreferences, net::Encode(p));
    }
    void KeepAlive() { (void)ch->Send(net::MessageType::Ping, net::Encode(net::PingMsg{1, NowUs()})); }
    std::optional<net::UdpOfferMsg> WaitOffer(int ms) {
        for (int i = 0; i < ms / 10; ++i) {
            {
                std::lock_guard lock(mu);
                if (offer) return offer;
            }
            std::this_thread::sleep_for(10ms);
        }
        return std::nullopt;
    }
    ~TestClient() {
        if (rx.joinable()) {
            rx.request_stop();
            if (ch) ch->Shutdown();
            rx.join();
        }
    }
};

template <typename F>
bool WaitFor(F&& f, int ms) {
    for (int i = 0; i < ms / 10; ++i) {
        if (f()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return f();
}

encoder::EncodedFrame MakeFrame(std::uint64_t n, bool key, std::size_t size) {
    encoder::EncodedFrame f;
    f.data = Bytes(size, static_cast<std::uint8_t>(n));
    f.keyframe = key;
    f.frameNumber = n;
    f.captureUs = NowUs();
    return f;
}

TEST(R53Integration, TlsHandshakeThenUdpProbeCarriesEncryptedAudioVideoAndPing) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    TestHost h(47981);
    ASSERT_TRUE(h.server->Start().has_value());
    TestClient c;
    ASSERT_TRUE(c.Connect(h, "r53-udp-client"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 2000));

    c.SendPrefs(true);
    auto offer = c.WaitOffer(2000);
    ASSERT_TRUE(offer.has_value());
    EXPECT_NE(offer->port, 0);
    EXPECT_EQ(h.server->Stats().transport, net::UdpTransportState::Probing);

    std::mutex mu;
    std::vector<std::vector<std::uint8_t>> udpVideo, udpAudio;
    std::atomic<int> pongs{0};
    udp::UdpMediaClient::Callbacks cb;
    cb.onVideo = [&](std::vector<std::uint8_t> p, bool) {
        std::lock_guard lock(mu);
        udpVideo.push_back(std::move(p));
    };
    cb.onAudio = [&](std::span<const std::uint8_t> p) {
        std::lock_guard lock(mu);
        udpAudio.emplace_back(p.begin(), p.end());
    };
    cb.onPong = [&](std::span<const std::uint8_t>) { ++pongs; };
    auto client = udp::UdpMediaClient::Create("127.0.0.1", *offer, std::move(cb));
    ASSERT_TRUE(client.has_value());
    const auto t0 = NowUs();
    ASSERT_TRUE((*client)->Probe(1500).has_value());
    std::printf("[R53-E2E] loopback UDP probe completed in %.1f ms\n", (NowUs() - t0) / 1000.0);
    (void)c.ch->Send(net::MessageType::UdpStatus, net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Active, {}}));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().transport == net::UdpTransportState::UdpActive; }, 2000));

    // Encrypted video (IDR of 150 KB -> ~131 datagrams, then P-frames), audio and ping over UDP.
    std::vector<encoder::EncodedFrame> sent;
    sent.push_back(MakeFrame(1, true, 150'000));
    for (std::uint64_t n = 2; n <= 6; ++n) sent.push_back(MakeFrame(n, false, 20'000));
    for (const auto& f : sent) {
        auto copy = f;
        h.server->OfferFrame(std::move(copy));
        std::this_thread::sleep_for(5ms);
    }
    for (std::uint32_t i = 0; i < 10; ++i) {
        h.server->OfferAudioFrame(host::OutboundAudioFrame{i, NowUs(), Bytes(320, static_cast<std::uint8_t>(i))});
    }
    for (std::uint32_t i = 0; i < 3; ++i) ASSERT_TRUE((*client)->SendPing(net::Encode(net::PingMsg{i, NowUs()})).has_value());
    ASSERT_TRUE(WaitFor([&] {
        std::lock_guard lock(mu);
        return udpVideo.size() == sent.size() && udpAudio.size() == 10 && pongs.load() >= 3;
    }, 3000));
    {
        std::lock_guard lock(mu);
        for (std::size_t i = 0; i < sent.size(); ++i) {
            ASSERT_GT(udpVideo[i].size(), net::VideoFrameHeaderMsg::kSize);
            auto hdr = net::DecodeVideoFrameHeader(udpVideo[i]);
            ASSERT_TRUE(hdr.has_value());
            EXPECT_EQ(hdr->frameNumber, sent[i].frameNumber);
            EXPECT_EQ(hdr->keyframe, sent[i].keyframe);
            EXPECT_TRUE(std::equal(udpVideo[i].begin() + net::VideoFrameHeaderMsg::kSize, udpVideo[i].end(), sent[i].data.begin(),
                                   sent[i].data.end()));
        }
        auto ah = net::DecodeAudioFrameHeader(udpAudio[3]);
        ASSERT_TRUE(ah.has_value());
        EXPECT_EQ(ah->sequence, 3u);
    }
    {
        std::lock_guard lock(c.mu);
        EXPECT_TRUE(c.tcpVideo.empty());  // media really moved off TCP
        EXPECT_TRUE(c.tcpAudio.empty());
    }
    const auto ms = (*client)->Stats();
    EXPECT_EQ(ms.replayRejects, 0u);
    EXPECT_EQ(ms.authFailures, 0u);
    EXPECT_EQ(ms.framesIncomplete, 0u);
    EXPECT_EQ(h.server->Stats().state, host::SessionState::Streaming);
    (*client)->Stop();
}

TEST(R53Integration, UdpBlackholeAtProbeFallsBackToTcpAndKeepsSession) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    TestHost h(47982);
    ASSERT_TRUE(h.server->Start().has_value());
    TestClient c;
    ASSERT_TRUE(c.Connect(h, "r53-blackhole-probe"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 2000));
    c.SendPrefs(true);
    auto offer = c.WaitOffer(2000);
    ASSERT_TRUE(offer.has_value());
    auto client = udp::UdpMediaClient::Create("127.0.0.1", *offer, {});
    ASSERT_TRUE(client.has_value());
    (*client)->TestImpairment().blackholeTx = true;  // UDP blocked
    (*client)->TestImpairment().blackholeRx = true;
    const auto t0 = NowUs();
    auto probe = (*client)->Probe(1200);
    const double probeMs = (NowUs() - t0) / 1000.0;
    ASSERT_FALSE(probe.has_value());
    std::printf("[R53-FALLBACK] probe blackholed: timed out after %.0f ms -> TCP fallback\n", probeMs);
    EXPECT_GE(probeMs, 1100.0);
    EXPECT_LE(probeMs, 1600.0);
    (void)c.ch->Send(net::MessageType::UdpStatus,
                     net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Fallback, net::UdpFallbackReason::ProbeTimeout}));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().transport == net::UdpTransportState::TcpFallback; }, 2000));
    EXPECT_EQ(h.server->Stats().lastFallbackReason, net::UdpFallbackReason::ProbeTimeout);
    h.server->OfferFrame(MakeFrame(1, true, 40'000));
    h.server->OfferAudioFrame(host::OutboundAudioFrame{1, NowUs(), Bytes(320, 1)});
    ASSERT_TRUE(WaitFor([&] {
        std::lock_guard lock(c.mu);
        return c.tcpVideo.size() == 1 && c.tcpAudio.size() == 1;
    }, 2000));
    EXPECT_EQ(h.server->Stats().state, host::SessionState::Streaming);
    EXPECT_FALSE(c.closed.load());
    (*client)->Stop();
}

TEST(R53Integration, RuntimeUdpBlackholeFallsBackToTcpWithoutDroppingSession) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    TestHost h(47983);
    ASSERT_TRUE(h.server->Start().has_value());
    TestClient c;
    ASSERT_TRUE(c.Connect(h, "r53-blackhole-runtime"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 2000));
    c.SendPrefs(true);
    auto offer = c.WaitOffer(2000);
    ASSERT_TRUE(offer.has_value());
    std::atomic<int> udpFrames{0};
    udp::UdpMediaClient::Callbacks cb;
    cb.onVideo = [&](std::vector<std::uint8_t>, bool) { ++udpFrames; };
    auto client = udp::UdpMediaClient::Create("127.0.0.1", *offer, std::move(cb));
    ASSERT_TRUE(client.has_value());
    ASSERT_TRUE((*client)->Probe(1500).has_value());
    (void)c.ch->Send(net::MessageType::UdpStatus, net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Active, {}}));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().transport == net::UdpTransportState::UdpActive; }, 2000));
    h.server->OfferFrame(MakeFrame(1, true, 30'000));
    ASSERT_TRUE(WaitFor([&] { return udpFrames.load() == 1; }, 2000));

    // The path dies (VPN route change / firewall): nothing passes in either direction any more.
    (*client)->TestImpairment().blackholeTx = true;
    (*client)->TestImpairment().blackholeRx = true;
    const int keyBefore = h.keyRequests.load();
    const auto t0 = NowUs();
    bool fellBack = false;
    while (NowUs() - t0 < 9'000'000) {  // R7.0: host UDP silence threshold 5.5 s (UdpResilience.h)
        c.KeepAlive();  // the real client keeps TCP alive with ClientStats every second
        if (h.server->Stats().transport == net::UdpTransportState::TcpFallback) {
            fellBack = true;
            break;
        }
        std::this_thread::sleep_for(100ms);
    }
    ASSERT_TRUE(fellBack);
    const double detectMs = (NowUs() - t0) / 1000.0;
    std::printf("[R53-FALLBACK] runtime blackhole detected by host after %.0f ms -> TCP-TLS, IDR requested\n", detectMs);
    EXPECT_EQ(h.server->Stats().lastFallbackReason, net::UdpFallbackReason::HostRxTimeout);
    EXPECT_GT(h.keyRequests.load(), keyBefore);  // chain restarts with an IDR on TCP
    ASSERT_TRUE(WaitFor([&] {
        std::lock_guard lock(c.mu);
        return !c.statuses.empty() && c.statuses.back().code == net::UdpStatusCode::Fallback;
    }, 2000));
    h.server->OfferFrame(MakeFrame(2, true, 30'000));
    ASSERT_TRUE(WaitFor([&] {
        std::lock_guard lock(c.mu);
        return c.tcpVideo.size() == 1;
    }, 2000));
    EXPECT_EQ(h.server->Stats().state, host::SessionState::Streaming);
    EXPECT_FALSE(c.closed.load());
    (*client)->Stop();
}

TEST(R53Integration, PlaintextSessionNeverOffersUdpKey) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    HostConfig cfg;
    cfg.bindAddress = "127.0.0.1";
    cfg.port = 47984;
    cfg.useTls = false;
    cfg.requireConsentPrompt = false;
    const auto code = *security::SessionCode::Generate();
    host::StreamServer server(cfg, code, {});
    server.SetStreamConfig(net::StreamConfigMsg{1, 1280, 720, 30, 6000, 2560, 1440});
    ASSERT_TRUE(server.Start().has_value());
    auto raw = net::TcpSocket::Connect("127.0.0.1", cfg.port, 3000, false);
    ASSERT_TRUE(raw.has_value());
    net::MessageChannel ch(std::move(*raw));
    ASSERT_TRUE(net::RunClientHandshake(ch, code, "r53-plain", 5000, 5000).has_value());
    net::ClientPreferencesMsg p;
    p.preferredCodec = 1;
    p.flags = net::kPrefFlagUdpMedia;
    ASSERT_TRUE(ch.Send(net::MessageType::ClientPreferences, net::Encode(p)).has_value());
    bool sawOffer = false;
    for (int i = 0; i < 10; ++i) {
        auto m = ch.Receive(50);
        if (m && *m && (*m)->header.type == net::MessageType::UdpOffer) sawOffer = true;
    }
    EXPECT_FALSE(sawOffer);
    EXPECT_EQ(server.Stats().transport, net::UdpTransportState::TcpOnly);
    ch.Shutdown();
    server.Stop();
}

// ---- synthetic TCP vs UDP comparison (model, reproducible) ------------------------------------
// Bottleneck link 20 Mbit/s, 20 ms one-way delay, 1200 B segments/datagrams, deterministic 0.5 % loss.
// Traffic for 20 s: 60 fps video (25 KB P-frames, 120 KB IDR every 2 s), 20 ms audio (330 B), ping every 100 ms.
// TCP: one ordered byte stream; a lost segment is repaired one RTT later and everything behind it waits
//      (head-of-line). Congestion-window collapse and RTO (tail loss) are NOT modelled: this favours TCP and
//      is exactly where a real UDP gain could appear; only an in-person measurement can tell.
// UDP: same FIFO link, independent datagrams; a lost audio datagram is a gap, a lost video fragment drops
//      the frame, the rest of its P-chain is discarded and an IDR is sent one RTT later.
struct SimMetrics {
    double pingJitterMs = 0, pingP99Ms = 0, audioJitterMs = 0, audioP99LateMs = 0, videoP95Ms = 0, videoP99Ms = 0;
    int audioLost = 0, videoDelivered = 0, videoDropped = 0;
};

double Pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[static_cast<std::size_t>(p * static_cast<double>(v.size() - 1))];
}

SimMetrics RunTransportSim(bool udpMode, std::uint32_t lossPer10k) {
    constexpr double kBytesPerUs = 20e6 / 8 / 1e6;  // 2.5 B/us
    constexpr std::int64_t kProp = 20'000, kRtt = 40'000, kDur = 20'000'000;
    constexpr std::size_t kSeg = 1200;
    enum Kind { Video, Audio, Ping };
    struct Item { std::int64_t genUs; Kind kind; std::size_t bytes; int id; bool key; };
    std::vector<Item> items;
    int vid = 0;
    for (std::int64_t t = 0; t < kDur; t += 16'667) {
        const bool key = (vid % 120) == 0;
        items.push_back({t, Video, key ? 120'000u : 25'000u, vid++, key});
    }
    int aid = 0;
    for (std::int64_t t = 3'000; t < kDur; t += 20'000) items.push_back({t, Audio, 330, aid++, false});
    int pid = 0;
    for (std::int64_t t = 7'000; t < kDur; t += 100'000) items.push_back({t, Ping, 40, pid++, false});
    std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.genUs < b.genUs; });

    std::uint32_t lcg = 4242;
    auto lost = [&lcg, lossPer10k] {
        lcg = lcg * 1664525u + 1013904223u;
        return ((lcg >> 8) % 10000u) < lossPer10k;
    };
    std::int64_t linkFree = 0, lastDelivered = 0;
    std::vector<double> pingRtt, audioTransit, videoDeliver;
    SimMetrics m;
    bool chainBroken = false;
    std::int64_t idrDueUs = -1, lastIdrRequestUs = -1'000'000;
    for (auto& it : items) {
        if (udpMode && it.kind == Video && idrDueUs >= 0 && it.genUs >= idrDueUs) {
            it.key = true;  // the host answers the IDR request one RTT after the loss
            it.bytes = 120'000;
            idrDueUs = -1;
        }
        const std::size_t segs = (it.bytes + kSeg - 1) / kSeg;
        std::int64_t itemDone = 0;
        bool itemLost = false;
        for (std::size_t s = 0; s < segs; ++s) {
            const std::size_t b = std::min(kSeg, it.bytes - s * kSeg) + (udpMode ? 36 : 40);
            const std::int64_t start = std::max(linkFree, it.genUs);
            linkFree = start + static_cast<std::int64_t>(static_cast<double>(b) / kBytesPerUs);
            std::int64_t arrive = linkFree + kProp;
            if (lost()) {
                if (udpMode) {
                    itemLost = true;
                    continue;
                }
                arrive += kRtt;  // fast retransmit one RTT later
            }
            if (!udpMode) {
                arrive = std::max(arrive, lastDelivered);  // in-order byte stream: head-of-line blocking
                lastDelivered = arrive;
            }
            itemDone = std::max(itemDone, arrive);
        }
        switch (it.kind) {
            case Ping:
                if (!itemLost) pingRtt.push_back((itemDone - it.genUs + kProp) / 1000.0);  // + return path
                break;
            case Audio:
                if (itemLost) ++m.audioLost;
                else audioTransit.push_back((itemDone - it.genUs) / 1000.0);
                break;
            case Video:
                if (itemLost) {
                    ++m.videoDropped;
                    chainBroken = true;
                    if (idrDueUs < 0 && it.genUs - lastIdrRequestUs >= 300'000) {  // client + host 300 ms IDR cooldown
                        idrDueUs = it.genUs + kRtt;
                        lastIdrRequestUs = it.genUs;
                    }
                } else if (chainBroken && !it.key) {
                    ++m.videoDropped;
                } else {
                    chainBroken = false;
                    ++m.videoDelivered;
                    videoDeliver.push_back(itemDone / 1000.0);
                }
                break;
        }
    }
    auto jitter = [](const std::vector<double>& transit) {
        double j = 0;
        for (std::size_t i = 1; i < transit.size(); ++i) j += (std::fabs(transit[i] - transit[i - 1]) - j) / 16.0;
        return j;
    };
    m.pingJitterMs = jitter(pingRtt);
    m.pingP99Ms = Pct(pingRtt, 0.99);
    m.audioJitterMs = jitter(audioTransit);
    const double audioMin = audioTransit.empty() ? 0 : *std::min_element(audioTransit.begin(), audioTransit.end());
    m.audioP99LateMs = Pct(audioTransit, 0.99) - audioMin;
    std::vector<double> gaps;
    for (std::size_t i = 1; i < videoDeliver.size(); ++i) gaps.push_back(videoDeliver[i] - videoDeliver[i - 1]);
    m.videoP95Ms = Pct(gaps, 0.95);
    m.videoP99Ms = Pct(gaps, 0.99);
    return m;
}

TEST(R53Transport, SyntheticTcpVsUdpHeadOfLineComparison) {
    auto print = [](const char* name, std::uint32_t loss, const SimMetrics& m) {
        std::printf("[R53-TCPvsUDP] loss=%.2f%% %-4s pingJitter=%.2f ms pingP99=%.1f ms audioJitter=%.2f ms audioP99Late=%.1f ms "
                    "audioLost=%d videoInterval p95=%.1f p99=%.1f ms videoDelivered=%d videoDropped=%d\n",
                    loss / 100.0, name, m.pingJitterMs, m.pingP99Ms, m.audioJitterMs, m.audioP99LateMs, m.audioLost, m.videoP95Ms,
                    m.videoP99Ms, m.videoDelivered, m.videoDropped);
    };
    for (std::uint32_t loss : {0u, 1u, 5u, 50u}) {  // 0 %, 0.01 %, 0.05 %, 0.5 % per segment
        const auto tcp = RunTransportSim(false, loss);
        const auto udpm = RunTransportSim(true, loss);
        print("TCP", loss, tcp);
        print("UDP", loss, udpm);
        EXPECT_EQ(tcp.videoDropped, 0);  // TCP never drops: it delays
        if (loss == 0) {
            // Without loss both are the same FIFO bottleneck: UDP brings no magic latency gain.
            EXPECT_EQ(udpm.videoDropped, 0);
            EXPECT_NEAR(udpm.audioP99LateMs, tcp.audioP99LateMs, 1.0);
        } else {
            EXPECT_GE(udpm.videoDropped, 1);  // the price of no FEC/NACK (R5.4)
        }
        if (loss == 50u) {
            // Documented risk: without NACK/FEC, 0.5 % segment loss costs UDP most video frames (IDR recovery only).
            EXPECT_LT(udpm.videoDelivered, tcp.videoDelivered);
        }
    }
}

}  // namespace
}  // namespace orbit
