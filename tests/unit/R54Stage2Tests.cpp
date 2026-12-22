// R5.4 Stage 2: adaptive XOR FEC, selective NACK with deadline, UDP-aware ABR, loopback E2E under loss +
// reordering, and the reproducible synthetic sweep TCP-TLS vs UDP R5.3 vs UDP R5.4.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

#include "core/Clock.h"
#include "host/StreamServer.h"
#include "network/AdaptiveBitrate.h"
#include "network/Handshake.h"
#include "network/Protocol.h"
#include "network/Socket.h"
#include "network/UdpRecovery.h"
#include "network/UdpTransport.h"
#include "security/Crypto.h"
#include "security/Tls.h"

namespace orbit {
namespace {

using namespace std::chrono_literals;
namespace udp = net::udp;

std::vector<std::uint8_t> Bytes(std::size_t n, std::uint8_t seed) {
    std::vector<std::uint8_t> v(n);
    std::uint32_t x = seed * 2654435761u + 11;
    for (auto& b : v) {
        x = x * 1664525u + 1013904223u;
        b = static_cast<std::uint8_t>(x >> 24);
    }
    return v;
}

std::vector<std::uint8_t> Concat(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    auto r = a;
    r.insert(r.end(), b.begin(), b.end());
    return r;
}

struct Frame {
    std::vector<std::uint8_t> hdr, bits;
    std::vector<std::vector<std::uint8_t>> data, parity;
};

Frame MakeFecFrame(std::uint32_t id, bool key, std::size_t bytes, std::uint8_t parityCount) {
    Frame f;
    f.hdr = Bytes(25, 1);
    f.bits = Bytes(bytes, static_cast<std::uint8_t>(id));
    f.data = *udp::FragmentVideo(id, key, f.hdr, f.bits, udp::kMaxFecFragData);
    f.parity = udp::BuildParity(f.data, parityCount);
    return f;
}

// ---- 1. FEC ------------------------------------------------------------------------------------
TEST(R54Fec, InterleavedParityRecoversOneLossPerGroupAndBurstsUpToParityCount) {
    // 40 KB frame -> 35 data fragments of <= 1153 B, 4 interleaved parity groups.
    auto f = MakeFecFrame(1, true, 40'000, 4);
    ASSERT_EQ(f.data.size(), 35u);
    ASSERT_EQ(f.parity.size(), 4u);
    for (const auto& p : f.parity) EXPECT_LE(p.size(), udp::kMaxPlaintext);
    for (const auto& d : f.data) EXPECT_LE(d.size(), udp::kMaxPlaintext - udp::kParityHeader + udp::kVideoFragHeader);

    // (a) one loss in every group (indices 0,1,2,3 = a burst of 4 consecutive fragments) + the last one's group.
    udp::FrameReassembler r;
    udp::ReassemblyOutput out;
    for (std::size_t i = 4; i < f.data.size(); ++i) r.Add(f.data[i], 0, out);
    EXPECT_TRUE(out.frames.empty());
    for (const auto& p : f.parity) r.AddParity(p, 0, out);
    ASSERT_EQ(out.frames.size(), 1u);
    EXPECT_EQ(out.frames[0].payload, Concat(f.hdr, f.bits));  // bit-exact
    EXPECT_EQ(r.Stats().fecRecovered, 4u);
    EXPECT_EQ(r.Stats().fecRejected, 0u);

    // (b) the short last fragment itself is recoverable (length from lenXor).
    udp::FrameReassembler r2;
    udp::ReassemblyOutput o2;
    for (const auto& p : f.parity) r2.AddParity(p, 0, o2);  // parity first: also fine
    for (std::size_t i = 0; i + 1 < f.data.size(); ++i) r2.Add(f.data[i], 0, o2);
    ASSERT_EQ(o2.frames.size(), 1u);
    EXPECT_EQ(o2.frames[0].payload, Concat(f.hdr, f.bits));

    // (c) a single-fragment frame with one parity datagram (a duplicate) survives losing its only data packet.
    auto tiny = MakeFecFrame(7, false, 500, 1);
    udp::FrameReassembler r3;
    udp::ReassemblyOutput o3;
    r3.AddParity(tiny.parity[0], 0, o3);
    ASSERT_EQ(o3.frames.size(), 1u);
    EXPECT_EQ(o3.frames[0].payload, Concat(tiny.hdr, tiny.bits));
}

TEST(R54Fec, LossBeyondTheParityBudgetOrCorruptParityNeverProducesBadOutput) {
    auto f = MakeFecFrame(1, true, 40'000, 4);
    // Two losses in the same group (0 and 4): unrecoverable -> no output, frame given up later, IDR requested.
    udp::FrameReassembler r;
    udp::ReassemblyOutput out;
    for (std::size_t i = 0; i < f.data.size(); ++i) {
        if (i != 0 && i != 4) r.Add(f.data[i], 0, out);
    }
    for (const auto& p : f.parity) r.AddParity(p, 0, out);
    EXPECT_TRUE(out.frames.empty());
    EXPECT_EQ(r.Stats().fecRecovered, 0u);
    auto next = MakeFecFrame(2, false, 3'000, 0);
    for (const auto& d : next.data) r.Add(d, 10'000, out);
    r.Poll(400'000, out);
    EXPECT_TRUE(out.frames.empty());  // frame 2 is part of the broken chain
    EXPECT_TRUE(out.needKeyframe);
    EXPECT_EQ(r.Stats().incomplete, 1u);

    // A parity whose length field is inconsistent (buggy sender) is rejected, never stored as data.
    udp::FrameReassembler r2;
    udp::ReassemblyOutput o2;
    auto bad = f.parity[1];
    bad[9] ^= 0x5A;  // lenXor
    for (std::size_t i = 0; i < f.data.size(); ++i) {
        if (i != 5) r2.Add(f.data[i], 0, o2);  // 5 % 4 == 1 -> group 1
    }
    r2.AddParity(bad, 0, o2);
    EXPECT_TRUE(o2.frames.empty());
    EXPECT_EQ(r2.Stats().fecRejected, 1u);
    // Malformed parity headers are counted and ignored.
    std::vector<std::uint8_t> junk(20, 0);
    junk[4] = 4;  // count 4
    junk[6] = 3;  // index 3 ...
    junk[7] = 2;  // ... >= parityCount 2
    r2.AddParity(junk, 0, o2);
    EXPECT_GE(r2.Stats().malformed, 1u);
    EXPECT_TRUE(o2.frames.empty());
}

TEST(R54Fec, AdaptiveParityIsMinimalWithoutLossScalesWithLossAndStaysCapped) {
    const std::size_t p = 22, k = 104;  // typical P-frame (25 KB) and IDR (120 KB) in fragments
    std::printf("[R54-FEC] parity per frame (P %zu dg / IDR %zu dg):\n", p, k);
    for (double loss : {0.0, 0.5, 1.0, 2.0, 3.0, 10.0}) {
        const auto pp = udp::ChooseParityCount(p, loss, false);
        const auto pk = udp::ChooseParityCount(k, loss, true);
        std::printf("[R54-FEC]   loss %4.1f%%: P %2u (%.1f%%)  IDR %2u (%.1f%%)\n", loss, pp, 100.0 * pp / p, pk, 100.0 * pk / k);
        EXPECT_LE(pp, p / 4);
        EXPECT_LE(pk, k / 4);
    }
    EXPECT_EQ(udp::ChooseParityCount(p, 0.0, false), 0);       // no parity on P-frames without loss
    EXPECT_LE(udp::ChooseParityCount(k, 0.0, true), k / 24 + 1);  // ~4 % on IDRs
    EXPECT_GT(udp::ChooseParityCount(p, 1.0, false), udp::ChooseParityCount(p, 0.5, false));
    EXPECT_GT(udp::ChooseParityCount(p, 3.0, false), udp::ChooseParityCount(p, 1.0, false));
    EXPECT_EQ(udp::ChooseParityCount(p, 10.0, false), udp::ChooseParityCount(p, 3.0, false));  // capped, not unbounded
}

// ---- 2. NACK -----------------------------------------------------------------------------------
TEST(R54Nack, InDeadlineRecoveryCompletesTheFrameBitExact) {
    udp::ReassemblyLimits lim;
    lim.nackEnabled = true;
    udp::FrameReassembler r(lim);
    r.SetRttUs(40'000);
    udp::RetransmitBuffer rtx;
    auto f = MakeFecFrame(1, true, 30'000, 0);
    rtx.Store(1, f.data, 0);
    udp::ReassemblyOutput out;
    for (std::size_t i = 0; i < f.data.size(); ++i) {
        if (i != 3 && i != 4 && i != 20) r.Add(f.data[i], 1'000 + static_cast<std::int64_t>(i), out);
    }
    EXPECT_TRUE(r.CollectNacks(2'000).empty());  // still arriving: not yet
    auto nacks = r.CollectNacks(10'000);           // silent for > nackDelay
    ASSERT_EQ(nacks.size(), 1u);
    EXPECT_EQ(nacks[0].frameId, 1u);
    EXPECT_EQ(nacks[0].indices, (std::vector<std::uint16_t>{3, 4, 20}));
    // Wire round trip, then the host resends from its bounded buffer.
    auto wire = udp::EncodeNacks(nacks);
    ASSERT_EQ(wire.size(), 1u);
    auto decoded = udp::DecodeNack(wire[0]);
    ASSERT_TRUE(decoded.has_value());
    std::uint64_t missing = 0;
    auto resend = rtx.Lookup((*decoded)[0], 30'000, 15'000, missing);
    EXPECT_EQ(resend.size(), 3u);
    EXPECT_EQ(missing, 0u);
    for (const auto& d : resend) r.Add(d, 50'000, out);
    ASSERT_EQ(out.frames.size(), 1u);
    EXPECT_EQ(out.frames[0].payload, Concat(f.hdr, f.bits));
    EXPECT_EQ(r.Stats().nackRecoveredFragments, 3u);
    EXPECT_EQ(r.Stats().nackRecoveredFrames, 1u);
    // A duplicate NACK right after is not served twice (15 ms resend gap).
    auto again = rtx.Lookup((*decoded)[0], 35'000, 15'000, missing);
    EXPECT_TRUE(again.empty());
}

TEST(R54Nack, PastDeadlineIsNotRequestedAndTheChainFallsBackToACooldownGatedIdr) {
    udp::ReassemblyLimits lim;
    lim.nackEnabled = true;
    udp::FrameReassembler r(lim);
    r.SetRttUs(40'000);
    udp::KeyframeRequestPolicy policy;
    auto key = MakeFecFrame(1, true, 10'000, 0);
    udp::ReassemblyOutput out;
    for (const auto& d : key.data) r.Add(d, 0, out);
    ASSERT_EQ(out.frames.size(), 1u);
    out = {};
    auto p = MakeFecFrame(2, false, 10'000, 0);
    for (std::size_t i = 1; i < p.data.size(); ++i) r.Add(p.data[i], 16'000, out);  // fragment 0 lost
    auto n1 = r.CollectNacks(30'000);
    ASSERT_EQ(n1.size(), 1u);                       // asked once ...
    EXPECT_TRUE(r.CollectNacks(90'000).empty());    // ... retry spacing respected ...
    auto n2 = r.CollectNacks(110'000);  // retry spacing max(20 ms, 1.5 RTT + 10 ms) = 70 ms
    ASSERT_EQ(n2.size(), 1u);                       // ... second and last attempt
    EXPECT_TRUE(r.CollectNacks(200'000).empty());   // attempts exhausted: no amplification
    // The retransmissions never come; a newer frame completes; the deadline passes.
    auto p3 = MakeFecFrame(3, false, 5'000, 0);
    for (const auto& d : p3.data) r.Add(d, 33'000, out);
    r.Poll(100'000, out);
    EXPECT_FALSE(out.needKeyframe);                 // still inside the recovery wait (2.5 RTT + 30 ms)
    r.Poll(300'000, out);
    EXPECT_TRUE(out.needKeyframe);
    EXPECT_TRUE(out.frames.empty());                // frame 3 never reaches the decoder (broken chain)
    policy.OnLoss();
    EXPECT_TRUE(policy.Poll(300'000));
    policy.OnLoss();
    EXPECT_FALSE(policy.Poll(400'000));             // cooldown-gated
    // A frame that first shows up after the deadline is never NACKed.
    udp::FrameReassembler late(lim);
    late.SetRttUs(40'000);
    udp::ReassemblyOutput o2;
    for (std::size_t i = 1; i < p.data.size(); ++i) late.Add(p.data[i], 0, o2);
    EXPECT_TRUE(late.CollectNacks(190'000).empty());  // 190 ms + RTT > 200 ms deadline
}

TEST(R54Nack, RetransmitBufferAndBudgetAreBoundedAgainstStorms) {
    udp::RetransmitBuffer::Limits lim;
    lim.maxAgeUs = 250'000;
    lim.maxFrames = 8;
    lim.maxBytes = 200'000;
    udp::RetransmitBuffer rtx(lim);
    for (std::uint32_t id = 1; id <= 40; ++id) {
        auto f = MakeFecFrame(id, false, 30'000, 0);
        rtx.Store(id, f.data, id * 16'667);
        EXPECT_LE(rtx.Frames(), lim.maxFrames);
        EXPECT_LE(rtx.Bytes(), lim.maxBytes);
    }
    std::uint64_t missing = 0;
    EXPECT_TRUE(rtx.Lookup(udp::NackEntry{1, false, {0}}, 700'000, 15'000, missing).empty());  // evicted
    EXPECT_EQ(missing, 1u);
    rtx.Prune(40 * 16'667 + 300'000);
    EXPECT_EQ(rtx.Frames(), 0u);  // aged out
    udp::TokenBucket bucket(1500.0, 200.0);
    int granted = 0;
    for (int i = 0; i < 1000; ++i) granted += bucket.Take(1'000'000) ? 1 : 0;  // a storm in one instant
    EXPECT_EQ(granted, 200);
    int later = 0;
    for (int i = 0; i < 1000; ++i) later += bucket.Take(1'100'000) ? 1 : 0;  // 100 ms later: +150
    EXPECT_EQ(later, 150);
}

TEST(R54Nack, WireFormatsRoundTripAndRejectMalformedInput) {
    std::vector<udp::NackEntry> many;
    for (std::uint32_t id = 0; id < 30; ++id) {
        udp::NackEntry e{id, false, {}};
        for (std::uint16_t i = 0; i < 40; ++i) e.indices.push_back(i);
        many.push_back(e);
    }
    many.push_back(udp::NackEntry{99, true, {}});
    const auto wire = udp::EncodeNacks(many);
    ASSERT_GT(wire.size(), 1u);  // split to stay within one datagram each
    std::size_t entries = 0;
    for (const auto& w : wire) {
        EXPECT_LE(w.size(), udp::kMaxPlaintext);
        auto d = udp::DecodeNack(w);
        ASSERT_TRUE(d.has_value());
        entries += d->size();
    }
    EXPECT_EQ(entries, many.size());
    EXPECT_FALSE(udp::DecodeNack(std::vector<std::uint8_t>{2, 1}).has_value());                    // version
    EXPECT_FALSE(udp::DecodeNack(std::vector<std::uint8_t>{1, 1, 0, 0, 0, 0, 0, 5}).has_value());  // truncated
    EXPECT_FALSE(udp::DecodeNack(std::vector<std::uint8_t>{1, 1, 0, 0, 0, 0, 1, 2, 0, 0, 0, 0}).has_value());  // whole+indices
    udp::UdpFeedback fb{1000, 12, 590, 3, 9, 4, 41'000};
    auto fd = udp::DecodeFeedback(udp::EncodeFeedback(fb));
    ASSERT_TRUE(fd.has_value());
    EXPECT_EQ(fd->lostDatagrams, 12u);
    EXPECT_EQ(fd->nackRecoveredFragments, 4u);
    EXPECT_EQ(fd->rttUs, 41'000u);
    EXPECT_FALSE(udp::DecodeFeedback(std::vector<std::uint8_t>(10, 1)).has_value());
    EXPECT_TRUE(udp::IsKnownChannel(static_cast<std::uint8_t>(udp::Channel::VideoParity)));
    EXPECT_FALSE(udp::IsKnownChannel(10));
    EXPECT_FALSE(net::IsKnownType(24));  // protocol boundaries unchanged
}

// ---- 3. ABR ------------------------------------------------------------------------------------
TEST(R54Abr, UnrecoveredUdpLossStepsDownSmoothlyRepairedLossDoesNotAndTcpIsUnchanged) {
    net::AbrConfig cfg;
    cfg.enabled = true;
    cfg.minBitrateKbps = 4000;
    cfg.maxBitrateKbps = 20'000;
    cfg.startupFraction = 1.0;
    net::AdaptiveBitrateController udpAbr(cfg), tcpAbr(cfg), repairedAbr(cfg);
    net::AbrSample good;
    good.rttMs = 20;
    good.jitterMs = 2;
    std::vector<std::uint32_t> trace;
    for (int t = 0; t < 30; ++t) {
        net::AbrSample s = good;
        s.udpActive = true;
        s.udpLossPct = 2.0;
        s.udpUnrecoveredFramesDelta = t < 12 ? 3 : 0;  // 12 s of unrecovered loss, then FEC/NACK keep up
        trace.push_back(udpAbr.Tick(s).currentBitrateKbps);
        net::AbrSample tcp = s;
        tcp.udpActive = false;  // the same numbers on TCP-TLS are ignored: R5.1-R5.3 behaviour
        EXPECT_EQ(tcpAbr.Tick(tcp).currentBitrateKbps, 20'000u);
        net::AbrSample rep = good;  // 2 % raw loss fully repaired (no unrecovered frames)
        rep.udpActive = true;
        rep.udpLossPct = 2.0;
        rep.udpRecoveredDelta = 40;
        EXPECT_EQ(repairedAbr.Tick(rep).currentBitrateKbps, 20'000u);
    }
    std::printf("[R54-ABR] unrecovered UDP loss (12 s) then clean:");
    for (auto k : trace) std::printf(" %u", k);
    std::printf("\n");
    EXPECT_LT(*std::min_element(trace.begin(), trace.end()), 20'000u);
    EXPECT_GE(*std::min_element(trace.begin(), trace.end()), cfg.minBitrateKbps);
    int downSteps = 0;
    for (std::size_t i = 1; i < trace.size(); ++i) {
        if (trace[i] < trace[i - 1]) {
            ++downSteps;
            EXPECT_GE(trace[i], trace[i - 1] * 79 / 100);  // at most -20 % per step
        }
    }
    EXPECT_LE(downSteps, 6);                  // hysteresis + cooldown: no step every tick
    EXPECT_GT(trace.back(), trace[11]);        // recovers once loss is repaired
    EXPECT_EQ(net::ToString(net::AbrReason::UdpLoss), "udp-loss");
    net::AbrSample severe = good;
    severe.udpActive = true;
    severe.udpUnrecoveredFramesDelta = 8;      // burst: immediate step
    net::AdaptiveBitrateController sev(cfg);
    const auto d = sev.Tick(severe);
    EXPECT_TRUE(d.changed);
    EXPECT_EQ(d.reason, net::AbrReason::UdpLoss);
}

// ---- 4. loopback E2E with loss + reordering ------------------------------------------------------
struct TestHost {
    std::shared_ptr<security::TlsIdentity> id;
    std::array<std::uint8_t, 32> fp{};
    security::SessionCode code;
    HostConfig cfg;
    std::unique_ptr<host::StreamServer> server;
    std::atomic<int> keyRequests{0};
    explicit TestHost(std::uint16_t port) : code(*security::SessionCode::Generate()) {
        id = *security::TlsIdentity::CreateSelfSigned();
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
        sc.bitrateKbps = 10'000;
        server->SetStreamConfig(sc);
    }
    ~TestHost() { server->Stop(); }
};

template <typename F>
bool WaitFor(F&& f, int ms) {
    for (int i = 0; i < ms / 10; ++i) {
        if (f()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return f();
}

struct E2EResult {
    int sent = 0, delivered = 0, corrupt = 0, idrs = 0;
    udp::MediaCounters client{}, host{};
};

E2EResult RunLossyLoopback(std::uint16_t port, std::uint32_t lossPerMille, std::uint32_t burstPerMille, std::uint32_t reorderPerMille) {
    E2EResult res;
    TestHost h(port);
    if (!h.server->Start()) return res;
    auto raw = net::TcpSocket::Connect("127.0.0.1", port, 3000, false);
    if (!raw) return res;
    auto tls = security::TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)), h.fp, 5000);
    if (!tls) return res;
    net::MessageChannel ch(std::move(*tls));
    if (!net::RunClientHandshake(ch, h.code, "r54-lossy", 5000, 5000)) return res;
    if (!WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 2000)) return res;
    std::mutex mu;
    std::optional<net::UdpOfferMsg> offer;
    std::jthread rx([&](std::stop_token st) {
        while (!st.stop_requested()) {
            auto m = ch.Receive(20);
            if (!m) return;
            if (!*m) continue;
            if ((*m)->header.type == net::MessageType::UdpOffer) {
                std::lock_guard lock(mu);
                if (auto o = net::DecodeUdpOffer((*m)->payload)) offer = *o;
            } else if ((*m)->header.type == net::MessageType::Ping) {
                (void)ch.Send(net::MessageType::Pong, (*m)->payload);
            }
        }
    });
    net::ClientPreferencesMsg prefs;
    prefs.preferredCodec = 1;
    prefs.flags = net::kPrefFlagUdpMedia | net::kPrefFlagUdpV2;
    (void)ch.Send(net::MessageType::ClientPreferences, net::Encode(prefs));
    if (!WaitFor([&] {
            std::lock_guard lock(mu);
            return offer.has_value();
        }, 2000)) {
        rx.request_stop();
        ch.Shutdown();
        return res;
    }
    // Sent frames by frameNumber, to verify every delivered payload bit-exactly.
    std::map<std::uint64_t, std::vector<std::uint8_t>> sentBits;
    std::mutex sentMu;
    std::atomic<int> delivered{0}, corrupt{0};
    udp::UdpMediaClient::Callbacks cb;
    cb.onVideo = [&](std::vector<std::uint8_t> payload, bool) {
        auto hdr = net::DecodeVideoFrameHeader(payload);
        std::lock_guard lock(sentMu);
        auto it = hdr ? sentBits.find(hdr->frameNumber) : sentBits.end();
        if (it == sentBits.end() || !std::equal(payload.begin() + net::VideoFrameHeaderMsg::kSize, payload.end(), it->second.begin(), it->second.end()) ||
            payload.size() - net::VideoFrameHeaderMsg::kSize != it->second.size()) {
            ++corrupt;
        }
        ++delivered;
    };
    cb.onVideoLoss = [&ch] {
        (void)ch.Send(net::MessageType::KeyframeRequest, net::EncodeU8(static_cast<std::uint8_t>(net::KeyframeReason::FramesDropped)));
    };
    udp::ReassemblyLimits lim;
    lim.startAwaitingKeyframe = true;
    lim.nackEnabled = true;
    net::UdpOfferMsg o;
    {
        std::lock_guard lock(mu);
        o = *offer;
    }
    auto client = udp::UdpMediaClient::Create("127.0.0.1", o, std::move(cb), lim);
    if (!client || !(*client)->Probe(1500)) {
        rx.request_stop();
        ch.Shutdown();
        return res;
    }
    (*client)->SetRttUs(20'000);  // loopback has ~0 RTT; behave like a 20 ms LAN/VPN path
    (*client)->ActivateVideo(NowUs());
    (void)ch.Send(net::MessageType::UdpStatus, net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Active, {}}));
    WaitFor([&] { return h.server->Stats().transport == net::UdpTransportState::UdpActive; }, 2000);
    auto& imp = (*client)->TestImpairment();
    imp.lossPerMille = lossPerMille;
    imp.burstStartPerMille = burstPerMille;
    imp.reorderPerMille = reorderPerMille;
    // 6 s at 60 fps: an IDR whenever requested (the encoder), P-frames of ~12 KB otherwise.
    int handled = h.keyRequests.load();
    const auto t0 = NowUs();
    std::int64_t nextStats = t0 + 1'000'000;
    for (std::uint64_t n = 1; n <= 360; ++n) {
        bool key = n == 1;
        if (h.keyRequests.load() > handled) {
            handled = h.keyRequests.load();
            key = true;
        }
        auto f = [&] {
            encoder::EncodedFrame e;
            e.data = Bytes(key ? 90'000 : 12'000, static_cast<std::uint8_t>(n));
            e.keyframe = key;
            e.frameNumber = n;
            e.captureUs = NowUs();
            return e;
        }();
        {
            std::lock_guard lock(sentMu);
            sentBits[n] = f.data;
        }
        res.idrs += key ? 1 : 0;
        h.server->OfferFrame(std::move(f));
        ++res.sent;
        const auto now = NowUs();
        if (now >= nextStats) {
            net::ClientStatsMsg s;
            s.receivedFpsX100 = 6000;
            (void)ch.Send(net::MessageType::ClientStats, net::Encode(s));
            (void)(*client)->SendPing(net::Encode(net::PingMsg{static_cast<std::uint32_t>(n), now}));
            nextStats = now + 500'000;
        }
        std::this_thread::sleep_until(std::chrono::steady_clock::now() + 16ms);
    }
    std::this_thread::sleep_for(400ms);
    res.delivered = delivered.load();
    res.corrupt = corrupt.load();
    res.client = (*client)->Stats();
    res.host = h.server->Stats().udp;
    EXPECT_EQ(h.server->Stats().state, host::SessionState::Streaming);
    (*client)->Stop();
    rx.request_stop();
    ch.Shutdown();
    return res;
}

TEST(R54Integration, LoopbackWithLossAndReorderingDeliversOnlyIntactFramesRecoveredByFecAndNack) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    const auto r = RunLossyLoopback(47995, 20, 0, 20);  // 2 % random loss + 2 % reordering
    std::printf("[R54-E2E] 2%% loss + 2%% reorder, 360 frames: delivered %d, corrupt %d, IDRs %d | fec %llu, nack %llu/%llu frags (%llu frames), "
                "incomplete %llu, parity sent %llu, host resent %llu, host loss EWMA %.2f%%\n",
                r.delivered, r.corrupt, r.idrs, static_cast<unsigned long long>(r.client.fecRecovered),
                static_cast<unsigned long long>(r.client.nackRecoveredFragments), static_cast<unsigned long long>(r.client.nackRequestedFragments),
                static_cast<unsigned long long>(r.client.nackRecoveredFrames), static_cast<unsigned long long>(r.client.framesIncomplete),
                static_cast<unsigned long long>(r.host.paritySent), static_cast<unsigned long long>(r.host.nackResent), r.host.feedbackLossPct);
    ASSERT_EQ(r.sent, 360);
    EXPECT_EQ(r.corrupt, 0);              // never a partial or corrupt frame
    EXPECT_GE(r.delivered, 330);          // >= ~92 % of frames despite 2 % datagram loss
    EXPECT_GT(r.client.fecRecovered + r.client.nackRecoveredFragments, 0u);
    EXPECT_GT(r.host.feedbackReports, 0u);
    EXPECT_GT(r.host.feedbackLossPct, 0.5);  // the host learned the loss and raised parity
}

TEST(R54Integration, LoopbackBurstLossIsRepairedWithoutCorruption) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    const auto r = RunLossyLoopback(47996, 0, 4, 0);  // ~1 % loss in bursts of 2-3 datagrams
    std::printf("[R54-E2E] ~1%% burst loss (2-3 dg), 360 frames: delivered %d, corrupt %d, IDRs %d | fec %llu, nack %llu/%llu frags, incomplete %llu\n",
                r.delivered, r.corrupt, r.idrs, static_cast<unsigned long long>(r.client.fecRecovered),
                static_cast<unsigned long long>(r.client.nackRecoveredFragments), static_cast<unsigned long long>(r.client.nackRequestedFragments),
                static_cast<unsigned long long>(r.client.framesIncomplete));
    ASSERT_EQ(r.sent, 360);
    EXPECT_EQ(r.corrupt, 0);
    EXPECT_GE(r.delivered, 330);
}

// ---- 5. synthetic sweep: TCP-TLS vs UDP R5.3 vs UDP R5.4 ------------------------------------------
// Model (deterministic, reproducible): bottleneck 20 Mbit/s FIFO, 20 ms one-way (RTT 40 ms), 60 fps for 20 s
// = 1200 frames, P-frames 25 KB, infinite GOP (IDR of 120 KB only at start and on request, as NVENC runs),
// ping every 100 ms. The UDP modes run the REAL FragmentVideo / BuildParity / FrameReassembler /
// KeyframeRequestPolicy / RetransmitBuffer / TokenBucket code; only the link is simulated.
//  TCP-TLS     : ordered stream, a lost segment is repaired one RTT later and everything behind it waits.
//                Congestion-window collapse / RTO are NOT modelled (this favours TCP).
//  UDP R5.3    : no pacing/FEC/NACK, R5.3 reassembler (IDR asked once) + 300 ms cooldown that drops requests.
//  UDP R5.4-S1 : Stage 1 only (IDR retry policy + pacing), no FEC/NACK.
//  UDP R5.4    : Stage 1 + adaptive FEC (loss learned from feedback) + selective NACK (200 ms deadline).
enum class Mode { Tcp, UdpR53, UdpR54S1, UdpR54 };
const char* ModeName(Mode m) {
    switch (m) {
        case Mode::Tcp: return "TCP-TLS   ";
        case Mode::UdpR53: return "UDP R5.3  ";
        case Mode::UdpR54S1: return "UDP R5.4S1";
        case Mode::UdpR54: return "UDP R5.4  ";
    }
    return "?";
}

struct SweepMetrics {
    int delivered = 0;
    double p95 = 0, p99 = 0, pingJitter = 0, overheadPct = 0;
    std::uint64_t fec = 0, nack = 0, idrRequests = 0;
};

double Pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[static_cast<std::size_t>(p * static_cast<double>(v.size() - 1))];
}

struct LossGen {
    std::uint32_t lcg = 4242;
    std::uint32_t per10k = 0;    // random loss
    std::uint32_t burstPer10k = 0;  // burst starts (each burst = 2 or 3 datagrams)
    std::uint32_t left = 0;
    bool Drop() {
        if (left > 0) {
            --left;
            return true;
        }
        lcg = lcg * 1664525u + 1013904223u;
        if (((lcg >> 8) % 10000u) < per10k) return true;
        if (burstPer10k && ((lcg >> 4) % 10000u) < burstPer10k) {
            left = 1 + ((lcg >> 20) & 1u);
            return true;
        }
        return false;
    }
};

SweepMetrics RunSweep(Mode mode, std::uint32_t lossPer10k, std::uint32_t burstPer10k) {
    constexpr double kBytesPerUs = 20e6 / 8 / 1e6;
    constexpr std::int64_t kProp = 20'000, kRtt = 40'000, kFrameUs = 16'667;
    constexpr int kFrames = 1200;
    constexpr std::size_t kP = 25'000, kIdr = 120'000;
    LossGen loss{4242, lossPer10k, burstPer10k};
    SweepMetrics m;
    std::vector<double> intervals, pingRtt;
    std::int64_t lastDeliver = -1;
    auto onDeliver = [&](std::int64_t t) {
        if (lastDeliver >= 0) intervals.push_back((t - lastDeliver) / 1000.0);
        lastDeliver = t;
        ++m.delivered;
    };

    if (mode == Mode::Tcp) {
        std::int64_t linkFree = 0, inOrder = 0;
        double dataBytes = 0, rtxBytes = 0;
        std::int64_t nextPing = 7'000;
        for (int f = 0; f < kFrames; ++f) {
            const std::int64_t gen = f * kFrameUs;
            while (nextPing < gen) {  // pings share the ordered stream (head-of-line)
                const std::int64_t start = std::max(linkFree, nextPing);
                linkFree = start + static_cast<std::int64_t>(80 / kBytesPerUs);
                std::int64_t arrive = linkFree + kProp;
                if (loss.Drop()) arrive += kRtt;
                inOrder = std::max(inOrder, arrive);
                pingRtt.push_back((inOrder - nextPing + kProp) / 1000.0);
                nextPing += 100'000;
            }
            const std::size_t bytes = (f == 0 ? kIdr : kP) + 25;
            const std::size_t segs = (bytes + 1199) / 1200;
            for (std::size_t s = 0; s < segs; ++s) {
                const std::size_t b = std::min<std::size_t>(1200, bytes - s * 1200) + 40;
                const std::int64_t start = std::max(linkFree, gen);
                linkFree = start + static_cast<std::int64_t>(static_cast<double>(b) / kBytesPerUs);
                std::int64_t arrive = linkFree + kProp;
                dataBytes += static_cast<double>(b);
                if (loss.Drop()) {
                    arrive += kRtt;
                    rtxBytes += static_cast<double>(b);
                }
                inOrder = std::max(inOrder, arrive);
            }
            onDeliver(inOrder);
        }
        m.overheadPct = 100.0 * rtxBytes / dataBytes;
    } else {
        const bool r53 = mode == Mode::UdpR53;
        const bool full = mode == Mode::UdpR54;
        udp::ReassemblyLimits lim;
        lim.signalEveryLoss = !r53;
        lim.nackEnabled = full;
        udp::FrameReassembler reasm(lim);
        reasm.SetRttUs(kRtt);
        udp::KeyframeRequestPolicy policy;
        policy.SetRttUs(kRtt);
        std::int64_t r53LastKey = -1'000'000'000;
        udp::RetransmitBuffer rtx;
        udp::TokenBucket budget(1500.0, 200.0);
        udp::PaceConfig pace;
        pace.bitrateKbps = 12'000;
        pace.fps = 60;
        double lossEwma = 0;
        std::uint64_t rxDg = 0, lostDg = 0, rxMark = 0, lostMark = 0;
        double dataBytes = 0, extraBytes = 0;
        std::int64_t linkFree = 0;
        // Events: client receives a datagram / host receives a NACK / host receives a key request.
        struct Ev {
            std::int64_t t;
            std::uint64_t seq;
            int kind;  // 0 data, 1 parity, 2 nack@host, 3 key@host
            std::size_t slot;
            bool operator>(const Ev& o) const { return t != o.t ? t > o.t : seq > o.seq; }
        };
        std::priority_queue<Ev, std::vector<Ev>, std::greater<>> q;
        std::vector<std::vector<std::uint8_t>> store;
        std::vector<std::vector<udp::NackEntry>> nackStore;
        std::uint64_t seq = 0;
        auto sendDg = [&](std::vector<std::uint8_t> dg, int kind, std::int64_t readyUs) {
            const std::int64_t start = std::max(linkFree, readyUs);
            linkFree = start + static_cast<std::int64_t>(static_cast<double>(dg.size() + 36) / kBytesPerUs);
            if (loss.Drop()) {
                ++lostDg;
                return;
            }
            ++rxDg;
            store.push_back(std::move(dg));
            q.push(Ev{linkFree + kProp, seq++, kind, store.size() - 1});
        };
        bool keyPending = true;
        std::uint32_t frameId = 1;
        std::int64_t nextPing = 7'000, nextTick = 0, nextFeedback = 500'000;
        const std::int64_t end = kFrames * kFrameUs + 500'000;
        int framesGenerated = 0;
        auto handleOut = [&](udp::ReassemblyOutput& out, std::int64_t t) {
            bool request = false;
            if (r53) {
                if (out.needKeyframe && t - r53LastKey > 300'000) {
                    r53LastKey = t;
                    request = true;
                }
            } else {
                if (out.needKeyframe) policy.OnLoss();
                if (out.keyframeDelivered) policy.OnKeyframeDelivered();
                request = policy.Poll(t);
            }
            if (request) {
                ++m.idrRequests;
                q.push(Ev{t + kProp, seq++, 3, 0});
            }
            for (std::size_t i = 0; i < out.frames.size(); ++i) onDeliver(t);
            out = {};
        };
        udp::ReassemblyOutput out;
        for (std::int64_t t = 0; t < end;) {
            // next instant: frame generation, ping, client tick or queued event
            std::int64_t nextGen = framesGenerated < kFrames ? framesGenerated * kFrameUs : INT64_MAX;
            std::int64_t tn = std::min({nextGen, nextPing, nextTick, q.empty() ? INT64_MAX : q.top().t});
            t = tn;
            if (t >= end) break;
            if (t == nextGen) {
                const bool key = keyPending;
                keyPending = false;
                auto frags = *udp::FragmentVideo(frameId, key, std::vector<std::uint8_t>(25, 0),
                                                 std::vector<std::uint8_t>(key ? kIdr : kP, static_cast<std::uint8_t>(frameId)),
                                                 full ? udp::kMaxFecFragData : udp::kMaxVideoFragData);
                std::vector<std::vector<std::uint8_t>> parity;
                if (full) {
                    rtx.Store(frameId, frags, t);
                    parity = udp::BuildParity(frags, udp::ChooseParityCount(frags.size(), lossEwma, key));
                }
                const std::size_t total = frags.size() + parity.size();
                const auto sched = r53 ? std::vector<std::int64_t>(total, 0) : udp::ComputePaceSchedule(total, 1100, key, pace);
                for (std::size_t i = 0; i < frags.size(); ++i) {
                    dataBytes += static_cast<double>(frags[i].size());
                    sendDg(std::move(frags[i]), 0, t + sched[i]);
                }
                for (std::size_t i = 0; i < parity.size(); ++i) {
                    extraBytes += static_cast<double>(parity[i].size());
                    sendDg(std::move(parity[i]), 1, t + sched[frags.size() + i]);
                }
                ++frameId;
                ++framesGenerated;
                continue;
            }
            if (t == nextPing) {  // independent datagram: no head-of-line blocking
                const std::int64_t start = std::max(linkFree, t);
                linkFree = start + static_cast<std::int64_t>(80 / kBytesPerUs);
                if (!loss.Drop()) pingRtt.push_back((linkFree + kProp - t + kProp) / 1000.0);
                nextPing += 100'000;
                continue;
            }
            if (t == nextTick) {
                reasm.Poll(t, out);
                handleOut(out, t);
                if (full) {
                    auto nacks = reasm.CollectNacks(t);
                    if (!nacks.empty() && !loss.Drop()) {  // the NACK datagram can be lost too
                        nackStore.push_back(std::move(nacks));
                        q.push(Ev{t + kProp, seq++, 2, nackStore.size() - 1});
                    }
                }
                if (t >= nextFeedback) {  // feedback -> host loss EWMA (same formula as UdpMediaServer)
                    const double rx = static_cast<double>(rxDg - rxMark), lo = static_cast<double>(lostDg - lostMark);
                    if (rx + lo >= 20) {
                        const double pct = 100.0 * lo / (rx + lo);
                        lossEwma = pct > lossEwma ? 0.6 * pct + 0.4 * lossEwma : 0.85 * lossEwma + 0.15 * pct;
                    }
                    rxMark = rxDg;
                    lostMark = lostDg;
                    nextFeedback += 500'000;
                }
                nextTick += 2'000;
                continue;
            }
            const Ev ev = q.top();
            q.pop();
            if (ev.kind == 0) {
                reasm.Add(store[ev.slot], t, out);
                store[ev.slot].clear();
                store[ev.slot].shrink_to_fit();
                handleOut(out, t);
            } else if (ev.kind == 1) {
                reasm.AddParity(store[ev.slot], t, out);
                store[ev.slot].clear();
                store[ev.slot].shrink_to_fit();
                handleOut(out, t);
            } else if (ev.kind == 2) {
                std::uint64_t missing = 0;
                for (const auto& e : nackStore[ev.slot]) {
                    for (auto& f : rtx.Lookup(e, t, 15'000, missing)) {
                        if (!budget.Take(t)) break;
                        extraBytes += static_cast<double>(f.size());
                        sendDg(std::move(f), 0, t);
                    }
                }
                nackStore[ev.slot].clear();
            } else {
                keyPending = true;  // NVENC answers with an IDR on the next frame
            }
        }
        m.overheadPct = dataBytes > 0 ? 100.0 * extraBytes / dataBytes : 0;
        m.fec = reasm.Stats().fecRecovered;
        m.nack = reasm.Stats().nackRecoveredFragments;
    }
    m.p95 = Pct(intervals, 0.95);
    m.p99 = Pct(intervals, 0.99);
    double jit = 0;
    for (std::size_t i = 1; i < pingRtt.size(); ++i) jit += std::abs(pingRtt[i] - pingRtt[i - 1]);
    m.pingJitter = pingRtt.size() > 1 ? jit / static_cast<double>(pingRtt.size() - 1) : 0;
    return m;
}

TEST(R54Sweep, SyntheticTcpVsUdpR53VsUdpR54) {
    struct Case {
        const char* name;
        std::uint32_t random, burst;
    };
    const Case cases[] = {{"0%", 0, 0}, {"0.5%", 50, 0}, {"1%", 100, 0}, {"2%", 200, 0}, {"3%", 300, 0}, {"1% burst", 0, 40}};
    std::map<std::string, std::map<Mode, SweepMetrics>> all;
    for (const auto& c : cases) {
        for (Mode mode : {Mode::Tcp, Mode::UdpR53, Mode::UdpR54S1, Mode::UdpR54}) {
            const auto r = RunSweep(mode, c.random, c.burst);
            all[c.name][mode] = r;
            std::printf("[R54-SWEEP] loss=%-8s %s delivered=%4d/1200 video p95=%7.1f p99=%7.1f ms pingJitter=%5.2f ms overhead=%5.1f%% "
                        "fecRec=%5llu nackRec=%5llu idrReq=%4llu\n",
                        c.name, ModeName(mode), r.delivered, r.p95, r.p99, r.pingJitter, r.overheadPct,
                        static_cast<unsigned long long>(r.fec), static_cast<unsigned long long>(r.nack),
                        static_cast<unsigned long long>(r.idrRequests));
        }
    }
    // Honest assertions only: what the model shows, not what we would like.
    EXPECT_EQ(all["0%"][Mode::UdpR54].delivered, 1200);
    EXPECT_LT(all["0%"][Mode::UdpR54].overheadPct, 3.0);  // FEC is near-silent without loss
    for (const char* k : {"0.5%", "1%", "2%", "3%", "1% burst"}) {
        EXPECT_GE(all[k][Mode::UdpR54].delivered, all[k][Mode::UdpR54S1].delivered) << k;
        EXPECT_GT(all[k][Mode::UdpR54].delivered, all[k][Mode::UdpR53].delivered) << k;
        EXPECT_LE(all[k][Mode::UdpR54].overheadPct, 30.0) << k;
    }
}

}  // namespace
}  // namespace orbit
