// R5.4 Stage 1: root cause of the "video frozen at 0 fps on UDP at every bitrate" R5.3 field failure,
// IDR request retry, micro-pacing, socket buffers / MTU budget and the video-liveness fallback watchdog.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "core/Clock.h"
#include "host/StreamServer.h"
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
    std::uint32_t x = seed * 2654435761u + 7;
    for (auto& b : v) {
        x = x * 1664525u + 1013904223u;
        b = static_cast<std::uint8_t>(x >> 24);
    }
    return v;
}

// ---- 1. root cause reproduction -----------------------------------------------------------------
// Model of the field setup: 60 fps, infinite GOP (IDR only on request), P-frames of ~20 fragments,
// IDR of ~130 fragments (150 KB), 1 % random datagram loss, IDR answer one RTT (40 ms) after the request.
struct FreezeResult {
    int delivered = 0, deliveredLast10s = 0, keyRequests = 0, idrsSent = 0;
};

FreezeResult RunFreezeModel(bool r53) {
    udp::ReassemblyLimits lim;
    lim.signalEveryLoss = !r53;
    udp::FrameReassembler reasm(lim);
    udp::KeyframeRequestPolicy policy;  // R5.4 client
    std::int64_t r53LastKeyUs = -1'000'000'000;
    std::uint32_t lcg = 99;
    auto lost = [&lcg] {
        lcg = lcg * 1664525u + 1013904223u;
        return ((lcg >> 8) % 1000u) < 10u;  // 1 %
    };
    FreezeResult res;
    std::int64_t idrDueUs = 0;  // first frame is an IDR
    constexpr std::int64_t kDur = 30'000'000, kFrameUs = 16'667, kRtt = 40'000;
    std::uint32_t frameId = 1;
    for (std::int64_t t = 0; t < kDur; t += kFrameUs, ++frameId) {
        const bool key = idrDueUs >= 0 && t >= idrDueUs;
        if (key) {
            idrDueUs = -1;
            ++res.idrsSent;
        }
        auto frags = *udp::FragmentVideo(frameId, key, Bytes(25, 1), Bytes(key ? 150'000 : 22'000, static_cast<std::uint8_t>(frameId)));
        udp::ReassemblyOutput out;
        for (std::size_t i = 0; i < frags.size(); ++i) {
            if (!lost()) reasm.Add(frags[i], t + static_cast<std::int64_t>(i) * 20, out);
        }
        for (std::int64_t tick = t; tick < t + kFrameUs; tick += 5'000) reasm.Poll(tick, out);
        bool request = false;
        if (r53) {
            // R5.3 client: needKeyframe only on the transition into "broken"; a signal inside the 300 ms
            // cooldown was dropped, never deferred.
            if (out.needKeyframe && t - r53LastKeyUs > 300'000) {
                r53LastKeyUs = t;
                request = true;
            }
        } else {
            if (out.needKeyframe) policy.OnLoss();
            if (out.keyframeDelivered) policy.OnKeyframeDelivered();
            request = policy.Poll(t + kFrameUs);
        }
        if (request) {
            ++res.keyRequests;
            if (idrDueUs < 0) idrDueUs = t + kRtt;
        }
        res.delivered += static_cast<int>(out.frames.size());
        if (t >= kDur - 10'000'000) res.deliveredLast10s += static_cast<int>(out.frames.size());
    }
    return res;
}

TEST(R54Freeze, ReproducesR53PermanentFreezeAndR54Recovers) {
    const auto before = RunFreezeModel(true);
    const auto after = RunFreezeModel(false);
    std::printf("[R54-FREEZE] 30 s @60 fps, 1%% loss, infinite GOP: R5.3 delivered %d frames (last 10 s: %d), key requests %d, IDRs %d\n",
                before.delivered, before.deliveredLast10s, before.keyRequests, before.idrsSent);
    std::printf("[R54-FREEZE]                                   R5.4 delivered %d frames (last 10 s: %d), key requests %d, IDRs %d\n",
                after.delivered, after.deliveredLast10s, after.keyRequests, after.idrsSent);
    // R5.3: once a requested IDR loses one fragment nothing ever asks again -> video stays frozen.
    EXPECT_EQ(before.deliveredLast10s, 0);
    EXPECT_LE(before.keyRequests, 3);
    // R5.4: the request is retried until a keyframe gets through; video keeps coming back.
    EXPECT_GT(after.deliveredLast10s, 10);
    EXPECT_GT(after.delivered, before.delivered * 3);
}

TEST(R54Freeze, ReassemblerSignalsEveryLossWhileBrokenAndStartsAwaitingKeyframe) {
    udp::ReassemblyLimits lim;
    udp::FrameReassembler r(lim);
    udp::ReassemblyOutput out;
    auto add = [&](std::uint32_t id, bool key, std::int64_t now, bool dropLast) {
        auto fr = *udp::FragmentVideo(id, key, Bytes(25, 1), Bytes(key ? 40'000 : 5'000, static_cast<std::uint8_t>(id)));
        for (std::size_t i = 0; i + (dropLast ? 1 : 0) < fr.size(); ++i) r.Add(fr[i], now, out);
    };
    add(1, true, 0, false);
    ASSERT_EQ(out.frames.size(), 1u);
    EXPECT_TRUE(out.keyframeDelivered);
    out = {};
    add(2, false, 10'000, true);  // lost P-frame
    add(3, false, 20'000, false);
    r.Poll(60'000, out);
    EXPECT_TRUE(out.needKeyframe);
    EXPECT_TRUE(r.AwaitingKeyframe());
    out = {};
    add(4, true, 70'000, true);  // the answering IDR is lost too
    add(5, false, 80'000, false);
    r.Poll(200'000, out);
    EXPECT_TRUE(out.needKeyframe) << "R5.3 stayed silent here: the lost IDR was never re-requested";
    EXPECT_TRUE(out.frames.empty());
    const auto& s = r.Stats();
    EXPECT_EQ(s.incomplete, 2u);
    EXPECT_EQ(s.incompleteReorderTimeout, 2u);
    EXPECT_EQ(s.missingFragmentsAtDrop, 2u);
    EXPECT_GE(s.droppedBrokenChain, 2u);

    // Legacy R5.3 behaviour is still reproducible for comparison.
    udp::ReassemblyLimits legacy;
    legacy.signalEveryLoss = false;
    udp::FrameReassembler old(legacy);
    udp::ReassemblyOutput o2;
    auto addOld = [&](std::uint32_t id, bool key, std::int64_t now, bool dropLast) {
        auto fr = *udp::FragmentVideo(id, key, Bytes(25, 1), Bytes(key ? 40'000 : 5'000, static_cast<std::uint8_t>(id)));
        for (std::size_t i = 0; i + (dropLast ? 1 : 0) < fr.size(); ++i) old.Add(fr[i], now, o2);
    };
    addOld(1, true, 0, false);
    addOld(2, false, 10'000, true);
    addOld(3, false, 20'000, false);
    old.Poll(60'000, o2);
    EXPECT_TRUE(o2.needKeyframe);
    o2 = {};
    addOld(4, true, 70'000, true);
    addOld(5, false, 80'000, false);
    old.Poll(200'000, o2);
    EXPECT_FALSE(o2.needKeyframe);  // the R5.3 dead end

    // A v2 client starts awaiting the activation IDR: a P-frame that continues the TCP chain is dropped.
    udp::ReassemblyLimits start;
    start.startAwaitingKeyframe = true;
    udp::FrameReassembler fresh(start);
    udp::ReassemblyOutput o3;
    auto p = *udp::FragmentVideo(10, false, Bytes(25, 1), Bytes(3'000, 3));
    for (const auto& f : p) fresh.Add(f, 0, o3);
    EXPECT_TRUE(o3.frames.empty());
    auto k = *udp::FragmentVideo(11, true, Bytes(25, 1), Bytes(30'000, 4));
    for (const auto& f : k) fresh.Add(f, 1'000, o3);
    ASSERT_EQ(o3.frames.size(), 1u);
    EXPECT_TRUE(o3.frames[0].keyframe);
}

TEST(R54Freeze, KeyframeRequestPolicyDefersInsideCooldownAndRetriesUntilKeyframe) {
    udp::KeyframeRequestPolicy p;  // cooldown 300 ms, retry >= 600 ms
    p.OnLoss();
    EXPECT_TRUE(p.Poll(1'000'000));   // first loss: immediate
    p.OnLoss();                        // second loss inside the cooldown ...
    EXPECT_FALSE(p.Poll(1'100'000));  // ... is not sent yet ...
    EXPECT_TRUE(p.Poll(1'300'000));   // ... but deferred, not discarded (R5.3 discarded it)
    EXPECT_FALSE(p.Poll(1'500'000));
    EXPECT_TRUE(p.Awaiting());
    EXPECT_TRUE(p.Poll(1'900'000));   // no keyframe yet: retried after the retry interval
    EXPECT_FALSE(p.Poll(2'000'000));
    p.OnKeyframeDelivered();
    EXPECT_FALSE(p.Poll(5'000'000));  // satisfied: silence
    EXPECT_EQ(p.Requests(), 3u);
    p.SetRttUs(400'000);               // long RTT stretches the retry (3*rtt + 200 ms, max 1.5 s)
    EXPECT_EQ(p.RetryUs(), 1'400'000);
    udp::KeyframeRequestPolicy armed;
    armed.Arm(0);                      // activation: the host sends an IDR by itself
    EXPECT_FALSE(armed.Poll(100'000));
    EXPECT_TRUE(armed.Poll(700'000));  // it did not arrive: ask
}

// ---- 2. pacing, socket buffers, MTU ---------------------------------------------------------------
TEST(R54Pacing, ScheduleSpreadsLargeFramesWithinASubFrameBudget) {
    udp::PaceConfig pc;
    pc.bitrateKbps = 10'000;
    pc.fps = 60;
    const auto idr = udp::ComputePaceSchedule(131, 1164, true, pc);
    const auto pf = udp::ComputePaceSchedule(20, 1164, false, pc);
    const auto tiny = udp::ComputePaceSchedule(5, 600, false, pc);
    std::printf("[R54-PACE] 10 Mbit/s 60 fps: IDR 131 dg spread %.2f ms, P 20 dg spread %.2f ms, 5 dg %.2f ms\n",
                idr.back() / 1000.0, pf.back() / 1000.0, tiny.back() / 1000.0);
    for (std::size_t i = 0; i < pc.headBurst; ++i) EXPECT_EQ(idr[i], 0);
    EXPECT_TRUE(std::is_sorted(idr.begin(), idr.end()));
    EXPECT_GT(idr.back(), 10'000);                        // really spread (~33 us/dg at 40 Mbit/s floor)
    EXPECT_LE(idr.back(), pc.maxSpreadUs);                // never beyond the cap
    EXPECT_LE(pf.back(), 16'667 / 2 + 1);                 // P-frames: <= half a frame interval
    EXPECT_EQ(tiny.back(), 0);                            // small frames are not delayed at all
    pc.bitrateKbps = 60'000;                              // high bitrate: pace faster, still bounded
    const auto fast = udp::ComputePaceSchedule(131, 1164, true, pc);
    EXPECT_LT(fast.back(), idr.back());
}

TEST(R54Pacing, SocketBuffersAreEnlargedAndTheDatagramFitsTailscaleIpv6) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    auto s = udp::UdpSocket::Bind("127.0.0.1", 0);
    ASSERT_TRUE(s.has_value());
    std::printf("[R54-SOCK] effective SO_RCVBUF=%d SO_SNDBUF=%d\n", (*s)->RcvBufBytes(), (*s)->SndBufBytes());
    EXPECT_GE((*s)->RcvBufBytes(), udp::kSocketRcvBufBytes);
    EXPECT_GE((*s)->SndBufBytes(), udp::kSocketSndBufBytes);
    // 1200 B datagram + UDP 8 + IPv6 40 = 1248 <= 1280 (Tailscale TUN MTU): no IP fragmentation.
    EXPECT_LE(udp::kMaxDatagram + udp::kIpv6UdpOverhead, udp::kTailscaleTunMtu);
    EXPECT_EQ(udp::kHeaderSize + udp::kMaxPlaintext + udp::kTagSize, udp::kMaxDatagram);
}

// ---- 3. watchdog ----------------------------------------------------------------------------------
TEST(R54Watchdog, StallsOnlyWhenVideoIsSentButNeverProgresses) {
    udp::VideoLivenessWatchdog w({3'000'000, 20, 1'000'000});
    w.Arm(0);
    for (std::int64_t t = 0; t <= 2'900'000; t += 100'000) w.OnExpected(t, 6);  // 60 fps, nothing decoded
    EXPECT_FALSE(w.Stalled(2'900'000));
    w.OnExpected(3'000'000, 6);
    EXPECT_TRUE(w.Stalled(3'000'000));
    w.OnProgress(3'100'000);  // a frame got through
    EXPECT_FALSE(w.Stalled(3'200'000));

    // Static scene: the host produces nothing, so it never trips however long the screen is still.
    udp::VideoLivenessWatchdog s({3'000'000, 20, 1'000'000});
    s.Arm(0);
    EXPECT_FALSE(s.Stalled(60'000'000));
    // A few frames long ago and then a still scene: not "currently sending" -> no fallback.
    udp::VideoLivenessWatchdog q({3'000'000, 20, 1'000'000});
    q.Arm(0);
    q.OnExpected(100'000, 30);
    EXPECT_FALSE(q.Stalled(5'000'000));
    // Too few frames (cursor blink) -> no fallback.
    udp::VideoLivenessWatchdog b({3'000'000, 20, 1'000'000});
    b.Arm(0);
    for (std::int64_t t = 0; t < 4'000'000; t += 500'000) b.OnExpected(t, 1);
    EXPECT_FALSE(b.Stalled(4'000'000));
}

// ---- 4. end-to-end loopback (TLS control + UDP media) ----------------------------------------------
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
        sc.bitrateKbps = 8000;
        server->SetStreamConfig(sc);
    }
    ~TestHost() { server->Stop(); }
};

struct TestClient {
    std::unique_ptr<net::MessageChannel> ch;
    std::jthread rx;
    std::mutex mu;
    std::optional<net::UdpOfferMsg> offer;
    std::vector<net::UdpStatusMsg> statuses;
    std::vector<std::vector<std::uint8_t>> tcpVideo;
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
                    case net::MessageType::Ping: (void)ch->Send(net::MessageType::Pong, (*m)->payload); break;
                    case net::MessageType::Disconnect: closed = true; return;
                    default: break;
                }
            }
        });
        return true;
    }
    void SendPrefs() {
        net::ClientPreferencesMsg p;
        p.preferredCodec = 1;
        p.flags = net::kPrefFlagUdpMedia | net::kPrefFlagUdpV2;
        (void)ch->Send(net::MessageType::ClientPreferences, net::Encode(p));
    }
    void SendStats(std::uint32_t receivedFps) {
        net::ClientStatsMsg s;
        s.receivedFpsX100 = receivedFps * 100;
        (void)ch->Send(net::MessageType::ClientStats, net::Encode(s));
    }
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

// Brings a session to UDP-GCM active. The UDP client sends KeyframeRequests over TLS like the real client.
std::unique_ptr<udp::UdpMediaClient> ActivateUdp(TestHost& h, TestClient& c, std::atomic<int>& delivered,
                                                 std::atomic<int>& keyDelivered) {
    c.SendPrefs();
    auto offer = c.WaitOffer(2000);
    if (!offer || (offer->flags & net::kUdpOfferFlagV2) == 0) return nullptr;
    udp::UdpMediaClient::Callbacks cb;
    cb.onVideo = [&delivered, &keyDelivered](std::vector<std::uint8_t>, bool key) {
        ++delivered;
        if (key) ++keyDelivered;
    };
    auto* ch = c.ch.get();
    cb.onVideoLoss = [ch] {
        (void)ch->Send(net::MessageType::KeyframeRequest, net::EncodeU8(static_cast<std::uint8_t>(net::KeyframeReason::FramesDropped)));
    };
    udp::ReassemblyLimits lim;
    lim.startAwaitingKeyframe = true;
    auto client = udp::UdpMediaClient::Create("127.0.0.1", *offer, std::move(cb), lim);
    if (!client || !(*client)->Probe(1500)) return nullptr;
    (*client)->ActivateVideo(NowUs());
    (void)c.ch->Send(net::MessageType::UdpStatus, net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Active, {}}));
    if (!WaitFor([&] { return h.server->Stats().transport == net::UdpTransportState::UdpActive; }, 2000)) return nullptr;
    return std::move(*client);
}

TEST(R54Integration, ActivationIdrAndLostIdrIsRetriedUntilVideoFlows) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    TestHost h(47991);
    ASSERT_TRUE(h.server->Start().has_value());
    TestClient c;
    ASSERT_TRUE(c.Connect(h, "r54-idr-retry"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 2000));
    std::atomic<int> delivered{0}, keyDelivered{0};
    const int keyBeforeActivation = h.keyRequests.load();
    auto client = ActivateUdp(h, c, delivered, keyDelivered);
    ASSERT_TRUE(client);
    EXPECT_GT(h.keyRequests.load(), keyBeforeActivation);  // the host restarts the chain with an IDR

    // "Encoder": 60 fps P-frames; an IDR whenever the host was asked for one. The first two IDRs lose their
    // last fragment on the client side (simulated by blackholing video while they are sent).
    int idrsSent = 0, handled = h.keyRequests.load();
    std::uint64_t n = 1;
    const auto t0 = NowUs();
    while (NowUs() - t0 < 4'000'000 && delivered.load() < 30) {
        bool key = false;
        if (h.keyRequests.load() > handled) {
            handled = h.keyRequests.load();
            key = true;
        }
        if (key && idrsSent < 2) {
            client->TestImpairment().dropChannelMask = 1u << static_cast<int>(udp::Channel::Video);
            h.server->OfferFrame(MakeFrame(n++, true, 120'000));
            std::this_thread::sleep_for(60ms);  // let the paced IDR leave, all of it into the blackhole
            client->TestImpairment().dropChannelMask = 0;
            ++idrsSent;
        } else {
            h.server->OfferFrame(MakeFrame(n++, key, key ? 120'000 : 15'000));
            if (key) ++idrsSent;
        }
        std::this_thread::sleep_for(16ms);
    }
    const auto ms = client->Stats();
    std::printf("[R54-E2E] lost activation IDRs: %d IDRs sent, client key requests %llu, delivered %d (keyframes %d)\n", idrsSent,
                static_cast<unsigned long long>(ms.keyframeRequests), delivered.load(), keyDelivered.load());
    EXPECT_GE(idrsSent, 3);
    EXPECT_GE(ms.keyframeRequests, 2u);  // retried after the first answer was lost as well
    EXPECT_GE(keyDelivered.load(), 1);
    EXPECT_GE(delivered.load(), 30);
    EXPECT_EQ(h.server->Stats().transport, net::UdpTransportState::UdpActive);
    client->Stop();
}

TEST(R54Integration, VideoOnlyBlackholeFallsBackToTcpWithIdrAndKeepsSession) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    TestHost h(47992);
    ASSERT_TRUE(h.server->Start().has_value());
    TestClient c;
    ASSERT_TRUE(c.Connect(h, "r54-video-stall"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 2000));
    std::atomic<int> delivered{0}, keyDelivered{0};
    auto client = ActivateUdp(h, c, delivered, keyDelivered);
    ASSERT_TRUE(client);
    // Video datagrams vanish; audio, ping and pong keep flowing over UDP (the R5.3 field symptom).
    client->TestImpairment().dropChannelMask = 1u << static_cast<int>(udp::Channel::Video);
    const int keyBefore = h.keyRequests.load();
    int handled = keyBefore;
    const auto t0 = NowUs();
    std::int64_t nextStats = t0 + 1'000'000, nextPing = t0;
    std::uint64_t n = 1;
    bool fellBack = false;
    while (NowUs() - t0 < 10'000'000) {  // R7.0: host video-stall window 6 s (UdpResilience.h)
        const auto now = NowUs();
        // Like NVENC: an IDR whenever the host was asked for one (the client keeps asking while starved).
        int handledNow = h.keyRequests.load();
        const bool key = n == 1 || handledNow > handled;
        handled = handledNow;
        h.server->OfferFrame(MakeFrame(n, key, 12'000));
        h.server->OfferAudioFrame(host::OutboundAudioFrame{static_cast<std::uint32_t>(n), now, Bytes(300, 1)});
        ++n;
        if (now >= nextPing) {
            (void)client->SendPing(net::Encode(net::PingMsg{static_cast<std::uint32_t>(n), now}));
            nextPing = now + 200'000;
        }
        if (now >= nextStats) {
            c.SendStats(0);  // the real client reports received fps every second
            nextStats = now + 1'000'000;
        }
        if (h.server->Stats().transport == net::UdpTransportState::TcpFallback) {
            fellBack = true;
            break;
        }
        std::this_thread::sleep_for(16ms);
    }
    ASSERT_TRUE(fellBack);
    const double detectMs = (NowUs() - t0) / 1000.0;
    std::printf("[R54-WATCHDOG] video-only blackhole (ping/audio alive) -> host fell back after %.0f ms\n", detectMs);
    EXPECT_LE(detectMs, 8000.0);  // R7.0: window 3.5 -> 6 s
    EXPECT_EQ(h.server->Stats().lastFallbackReason, net::UdpFallbackReason::VideoStalled);
    EXPECT_GT(h.keyRequests.load(), keyBefore);
    ASSERT_TRUE(WaitFor([&] {
        std::lock_guard lock(c.mu);
        return !c.statuses.empty() && c.statuses.back().code == net::UdpStatusCode::Fallback &&
               c.statuses.back().reason == net::UdpFallbackReason::VideoStalled;
    }, 2000));
    h.server->OfferFrame(MakeFrame(n++, true, 30'000));
    ASSERT_TRUE(WaitFor([&] {
        std::lock_guard lock(c.mu);
        return !c.tcpVideo.empty();
    }, 2000));
    EXPECT_EQ(h.server->Stats().state, host::SessionState::Streaming);
    EXPECT_FALSE(c.closed.load());
    client->Stop();
}

TEST(R54Integration, StaticSceneOverUdpDoesNotFalselyFallBack) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    TestHost h(47993);
    ASSERT_TRUE(h.server->Start().has_value());
    TestClient c;
    ASSERT_TRUE(c.Connect(h, "r54-static"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 2000));
    std::atomic<int> delivered{0}, keyDelivered{0};
    auto client = ActivateUdp(h, c, delivered, keyDelivered);
    ASSERT_TRUE(client);
    h.server->OfferFrame(MakeFrame(1, true, 60'000));  // one IDR, then a perfectly still screen
    ASSERT_TRUE(WaitFor([&] { return delivered.load() == 1; }, 2000));
    const auto t0 = NowUs();
    std::int64_t nextStats = t0 + 1'000'000;
    while (NowUs() - t0 < 6'000'000) {
        const auto now = NowUs();
        (void)client->SendPing(net::Encode(net::PingMsg{1, now}));
        h.server->OfferAudioFrame(host::OutboundAudioFrame{1, now, Bytes(300, 2)});
        if (now >= nextStats) {
            c.SendStats(0);  // nothing new to receive: 0 fps, as on a real static scene
            nextStats = now + 1'000'000;
        }
        std::this_thread::sleep_for(100ms);
    }
    EXPECT_EQ(h.server->Stats().transport, net::UdpTransportState::UdpActive);
    EXPECT_EQ(h.server->Stats().udpFallbacks, 0u);
    EXPECT_FALSE(client->VideoStalled(NowUs()));
    std::printf("[R54-WATCHDOG] static scene 6 s over UDP: transport stays UDP-GCM, fallbacks 0\n");
    client->Stop();
}

TEST(R54Integration, ClientWatchdogDetectsFragmentsWithoutCompleteFrames) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    TestHost h(47994);
    ASSERT_TRUE(h.server->Start().has_value());
    TestClient c;
    ASSERT_TRUE(c.Connect(h, "r54-client-watchdog"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 2000));
    std::atomic<int> delivered{0}, keyDelivered{0};
    auto client = ActivateUdp(h, c, delivered, keyDelivered);
    ASSERT_TRUE(client);
    client->TestImpairment().lossPerMille = 300;  // 30 % loss: nearly every multi-fragment frame breaks
    const auto t0 = NowUs();
    std::uint64_t n = 1;
    bool stalled = false;
    while (NowUs() - t0 < 6'000'000) {
        h.server->OfferFrame(MakeFrame(n, n % 30 == 1, 20'000));
        ++n;
        c.SendStats(1);  // keep the host-side watchdog out of this test
        (void)client->SendPing(net::Encode(net::PingMsg{1, NowUs()}));  // keep host UDP rx alive
        if (client->VideoStalled(NowUs())) {
            stalled = true;
            break;
        }
        std::this_thread::sleep_for(16ms);
    }
    const auto ms = client->Stats();
    std::printf("[R54-WATCHDOG] client side: stalled=%d after %.0f ms, fragments %llu, delivered %llu, incomplete %llu\n", stalled ? 1 : 0,
                (NowUs() - t0) / 1000.0, static_cast<unsigned long long>(ms.videoFragmentsReceived),
                static_cast<unsigned long long>(ms.framesDelivered), static_cast<unsigned long long>(ms.framesIncomplete));
    EXPECT_TRUE(stalled);
    EXPECT_GT(ms.framesIncomplete, 0u);
    client->Stop();
}

}  // namespace
}  // namespace orbit
