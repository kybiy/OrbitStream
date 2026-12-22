// End-to-end tests of the host server, handshake and protocol over real
// loopback TCP sockets. No GPU is involved: frames are synthetic.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "host/StreamServer.h"
#include "library/GameLibrary.h"
#include "input/InputInjector.h"
#include "security/Tls.h"
#include "network/Handshake.h"
#include "network/Socket.h"

using namespace orbit;
using namespace std::chrono_literals;

namespace {

std::uint16_t NextPort() {
    static std::atomic<std::uint16_t> port{48100};
    return port++;
}

template <class Pred>
bool WaitFor(Pred pred, std::chrono::milliseconds timeout = 3s) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return pred();
}

// Receives the next message that is not a heartbeat.
Result<net::Message> NextNonPing(net::MessageChannel& ch) {
    for (int i = 0; i < 50; ++i) {
        auto m = ch.Receive(200);
        if (!m) return std::unexpected(m.error());
        if (!*m) continue;
        if ((*m)->header.type == net::MessageType::Ping) {
            (void)ch.Send(net::MessageType::Pong, (*m)->payload);
            continue;
        }
        return std::move(**m);
    }
    return MakeError(ErrorCode::Timeout, "no message");
}

encoder::EncodedFrame MakeFrame(std::uint64_t n, bool key) {
    encoder::EncodedFrame f;
    f.frameNumber = n;
    f.keyframe = key;
    f.captureUs = 1000 + static_cast<std::int64_t>(n);
    f.data.assign(1000 + n, static_cast<std::uint8_t>(n));
    return f;
}

struct Fixture {
    net::WinsockScope wsa;
    HostConfig config;
    security::SessionCode code = *security::SessionCode::Generate();
    std::atomic<int> started{0}, stopped{0}, keyframes{0};
    std::atomic<bool> consentAnswer{true};
    std::atomic<int> consentAsked{0};
    std::unique_ptr<host::StreamServer> server;

    explicit Fixture(bool consentPrompt = false, std::uint32_t maxFailures = 5) {
        config.port = NextPort();
        config.useTls = false;  // plaintext loopback protocol tests (TLS covered in TlsTests; never the user identity)
        config.requireConsentPrompt = consentPrompt;
        config.maxAuthFailures = maxFailures;
        config.authLockoutSeconds = 60;
        host::StreamServerCallbacks cb;
        cb.consent = [this](const std::string&, const std::string&) {
            ++consentAsked;
            return consentAnswer.load();
        };
        cb.onStreamingStarted = [this] { ++started; };
        cb.onStreamingStopped = [this] { ++stopped; };
        cb.onKeyframeRequested = [this] { ++keyframes; };
        server = std::make_unique<host::StreamServer>(config, code, cb);
        server->SetStreamConfig(net::StreamConfigMsg{1, 1280, 720, 30, 6000, 2560, 1440});
        EXPECT_TRUE(server->Start().has_value());
    }

    Result<net::MessageChannel*> Connect(std::unique_ptr<net::MessageChannel>& holder) {
        auto s = net::TcpSocket::ConnectLoopback("127.0.0.1", config.port, 2000);
        if (!s) return std::unexpected(s.error());
        holder = std::make_unique<net::MessageChannel>(std::move(*s));
        return holder.get();
    }
};

}  // namespace

TEST(R432, LockedHostStreamsSyntheticAudioAndVideoOverPinnedTlsAndRejectsClientUnlock) {
    net::WinsockScope winsock;
    auto identity = security::TlsIdentity::CreateSelfSigned(L"OrbitStream isolated test");
    ASSERT_TRUE(identity);
    HostConfig cfg;
    cfg.port = NextPort();
    cfg.useTls = true;
    cfg.requireConsentPrompt = false;
    auto code = *security::SessionCode::Generate();
    input::InputInjector input;
    input.SetSinkForTesting([](const INPUT&) { ADD_FAILURE() << "input reached sink while locked"; return 0u; }, true);
    input.SetHostLocked(true);
    host::StreamServerCallbacks callbacks;
    callbacks.onStreamingStarted = [&] { input.EnableByLocalUser(); };
    callbacks.onStreamingStopped = [&] { input.DisableAndRelease(); };
    callbacks.onInputEvent = [&](const net::InputEventMsg& e) { (void)input.Deliver(e, 1); };
    host::StreamServer server(cfg, code, callbacks);
    server.SetTlsIdentity(*identity);
    server.SetStreamConfig({1, 1280, 720, 30, 6000, 1280, 720});
    ASSERT_TRUE(server.Start());
    for (unsigned attempt = 1; attempt <= 2; ++attempt) {
        auto raw = net::TcpSocket::ConnectLoopback("127.0.0.1", cfg.port, 2000);
        ASSERT_TRUE(raw);
        auto tls = security::TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)),
                                                  (*identity)->FingerprintBytes(), 5000);
        ASSERT_TRUE(tls);
        EXPECT_TRUE((*tls)->ProtocolVersionName() == "TLS 1.2" || (*tls)->ProtocolVersionName() == "TLS 1.3");
        net::MessageChannel ch(std::move(*tls));
        ASSERT_TRUE(net::RunClientHandshake(ch, code, "isolated", 2000, 2000));
        ASSERT_TRUE(ch.Send(net::MessageType::InputEvent, net::Encode(net::InputEventMsg{1, 'W', 0, 0, 1})));
        ASSERT_TRUE(WaitFor([&] { return input.Counters().rejectedLocked == attempt; }));
        server.OfferFrame(MakeFrame(0, true));
        auto video = NextNonPing(ch);
        ASSERT_TRUE(video);
        EXPECT_EQ(video->header.type, net::MessageType::VideoFrame);
        server.OfferAudioFrame({1, 1000, {0, 1, 2}});
        auto audio = NextNonPing(ch);
        ASSERT_TRUE(audio);
        EXPECT_EQ(audio->header.type, net::MessageType::AudioFrame);
        ASSERT_TRUE(ch.Send(net::MessageType::InputStatus, net::Encode(net::InputStatusMsg{true, "unlock"})));
        auto end = NextNonPing(ch);
        ASSERT_TRUE(end);
        EXPECT_EQ(end->header.type, net::MessageType::Disconnect);
        EXPECT_TRUE(input.IsHostLocked());
        ASSERT_TRUE(WaitFor([&] { return server.Stats().state == host::SessionState::Listening; }));
    }
}

TEST(ServerIntegration, AuthenticatedClientReceivesFramesAndSessionEndsCleanly) {
    Fixture fx;
    std::unique_ptr<net::MessageChannel> ch;
    ASSERT_TRUE(fx.Connect(ch).has_value());
    auto cfg = net::RunClientHandshake(*ch, fx.code, "test-client", 2000, 2000);
    ASSERT_TRUE(cfg.has_value()) << cfg.error().Describe();
    EXPECT_EQ(cfg->width, 1280);
    EXPECT_EQ(cfg->sourceWidth, 2560);
    ASSERT_TRUE(WaitFor([&] { return fx.server->Stats().state == host::SessionState::Streaming; }));
    // The state becomes Streaming just before onStreamingStarted runs on the session thread.
    EXPECT_TRUE(WaitFor([&] { return fx.started.load() == 1; }));
    EXPECT_EQ(fx.started.load(), 1);
    EXPECT_EQ(fx.server->Stats().clientName, "test-client");

    fx.server->OfferFrame(MakeFrame(0, true));
    fx.server->OfferFrame(MakeFrame(1, false));
    for (std::uint64_t n = 0; n < 2; ++n) {
        auto m = NextNonPing(*ch);
        ASSERT_TRUE(m.has_value()) << m.error().Describe();
        ASSERT_EQ(m->header.type, net::MessageType::VideoFrame);
        auto h = net::DecodeVideoFrameHeader(m->payload);
        ASSERT_TRUE(h.has_value());
        EXPECT_EQ(h->frameNumber, n);
        EXPECT_EQ(h->keyframe, n == 0);
        EXPECT_EQ(m->payload.size() - net::VideoFrameHeaderMsg::kSize, 1000 + n);
    }

    // Remote input is disabled: events are rejected and counted, never injected.
    ASSERT_TRUE(ch->Send(net::MessageType::InputEvent, net::Encode(net::InputEventMsg{1, 0x41, 0, 0, 1})).has_value());
    ASSERT_TRUE(WaitFor([&] { return fx.server->Stats().rejectedInputEvents == 1; }));

    ASSERT_TRUE(ch->Send(net::MessageType::KeyframeRequest, net::EncodeU8(1)).has_value());
    ASSERT_TRUE(WaitFor([&] { return fx.keyframes.load() == 1; }));
    // After a keyframe request, P-frames are withheld until a keyframe arrives.
    fx.server->OfferFrame(MakeFrame(2, false));
    fx.server->OfferFrame(MakeFrame(3, true));
    auto m = NextNonPing(*ch);
    ASSERT_TRUE(m.has_value());
    EXPECT_EQ(net::DecodeVideoFrameHeader(m->payload)->frameNumber, 3u);

    ASSERT_TRUE(ch->Send(net::MessageType::Disconnect, net::EncodeU8(5)).has_value());
    ASSERT_TRUE(WaitFor([&] { return fx.server->Stats().state == host::SessionState::Listening; }));
    EXPECT_EQ(fx.stopped.load(), 1);
}

TEST(ServerIntegration, WrongCodeIsRejectedAndRepeatedFailuresLockOut) {
    Fixture fx(false, 2);
    auto wrong = *security::SessionCode::Generate();
    for (int i = 0; i < 2; ++i) {
        std::unique_ptr<net::MessageChannel> ch;
        ASSERT_TRUE(fx.Connect(ch).has_value());
        auto r = net::RunClientHandshake(*ch, wrong, "attacker", 2000, 2000);
        ASSERT_FALSE(r.has_value());
        EXPECT_EQ(r.error().code, ErrorCode::AuthFailed);
        ASSERT_TRUE(WaitFor([&] { return fx.server->Stats().state == host::SessionState::Listening; }));
    }
    // Locked out now: even the correct code is refused.
    std::unique_ptr<net::MessageChannel> ch;
    ASSERT_TRUE(fx.Connect(ch).has_value());
    auto r = net::RunClientHandshake(*ch, fx.code, "legit", 2000, 2000);
    ASSERT_FALSE(r.has_value());
    EXPECT_NE(r.error().message.find("locked"), std::string::npos) << r.error().message;
    EXPECT_EQ(fx.started.load(), 0);
}

TEST(ServerIntegration, LocalUserCanRefuseConsent) {
    Fixture fx(true);
    fx.consentAnswer = false;
    std::unique_ptr<net::MessageChannel> ch;
    ASSERT_TRUE(fx.Connect(ch).has_value());
    auto r = net::RunClientHandshake(*ch, fx.code, "client", 2000, 2000);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, ErrorCode::PermissionDenied);
    EXPECT_EQ(fx.consentAsked.load(), 1);
    EXPECT_EQ(fx.started.load(), 0);
}

TEST(ServerIntegration, ConsentIsNotAskedBeforeAuthentication) {
    Fixture fx(true);
    std::unique_ptr<net::MessageChannel> ch;
    ASSERT_TRUE(fx.Connect(ch).has_value());
    auto wrong = *security::SessionCode::Generate();
    ASSERT_FALSE(net::RunClientHandshake(*ch, wrong, "x", 2000, 2000).has_value());
    EXPECT_EQ(fx.consentAsked.load(), 0);  // unauthenticated peers cannot spam the user with prompts
}

TEST(ServerIntegration, GarbageFromPeerClosesConnectionAndServerKeepsListening) {
    Fixture fx;
    {
        auto s = net::TcpSocket::ConnectLoopback("127.0.0.1", fx.config.port, 2000);
        ASSERT_TRUE(s.has_value());
        const std::uint8_t junk[64] = {'G', 'E', 'T', ' ', '/', ' ', 'H', 'T', 'T', 'P'};
        ASSERT_TRUE(s->SendAll({std::span<const std::uint8_t>(junk)}).has_value());
        std::uint8_t buf[256];
        auto got = s->Receive(buf, 3000);  // server must close us
        EXPECT_FALSE(got.has_value());
    }
    ASSERT_TRUE(WaitFor([&] { return fx.server->Stats().state == host::SessionState::Listening; }));
    // A legitimate client can still connect afterwards.
    std::unique_ptr<net::MessageChannel> ch;
    ASSERT_TRUE(fx.Connect(ch).has_value());
    EXPECT_TRUE(net::RunClientHandshake(*ch, fx.code, "ok", 2000, 2000).has_value());
}

TEST(ServerIntegration, SecondClientIsRefusedWhileStreaming) {
    Fixture fx;
    std::unique_ptr<net::MessageChannel> first;
    ASSERT_TRUE(fx.Connect(first).has_value());
    ASSERT_TRUE(net::RunClientHandshake(*first, fx.code, "first", 2000, 2000).has_value());
    ASSERT_TRUE(WaitFor([&] { return fx.server->Stats().state == host::SessionState::Streaming; }));
    std::unique_ptr<net::MessageChannel> second;
    ASSERT_TRUE(fx.Connect(second).has_value());
    EXPECT_FALSE(net::RunClientHandshake(*second, fx.code, "second", 2000, 2000).has_value());
    EXPECT_EQ(fx.server->Stats().clientName, "first");
}

TEST(ServerIntegration, ManualDisconnectAndStopAreGracefulAndFast) {
    Fixture fx;
    std::unique_ptr<net::MessageChannel> ch;
    ASSERT_TRUE(fx.Connect(ch).has_value());
    ASSERT_TRUE(net::RunClientHandshake(*ch, fx.code, "c", 2000, 2000).has_value());
    ASSERT_TRUE(WaitFor([&] { return fx.server->Stats().state == host::SessionState::Streaming; }));
    fx.server->DisconnectClient();
    ASSERT_TRUE(WaitFor([&] { return fx.server->Stats().state == host::SessionState::Listening; }));
    EXPECT_EQ(fx.stopped.load(), 1);

    std::unique_ptr<net::MessageChannel> ch2;
    ASSERT_TRUE(fx.Connect(ch2).has_value());
    ASSERT_TRUE(net::RunClientHandshake(*ch2, fx.code, "c2", 2000, 2000).has_value());
    ASSERT_TRUE(WaitFor([&] { return fx.server->Stats().state == host::SessionState::Streaming; }));
    const auto t0 = std::chrono::steady_clock::now();
    fx.server->Stop();
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 2s);
    EXPECT_EQ(fx.server->Stats().state, host::SessionState::Stopped);
    // The client is told why the session ended.
    bool sawDisconnect = false;
    for (int i = 0; i < 20 && !sawDisconnect; ++i) {
        auto m = ch2->Receive(100);
        if (!m) break;
        if (*m && (*m)->header.type == net::MessageType::Disconnect) sawDisconnect = true;
    }
    EXPECT_TRUE(sawDisconnect);
}

TEST(ServerIntegration, NonLoopbackBindIsRefused) {
    net::WinsockScope wsa;
    auto s = net::TcpSocket::ListenLoopback("0.0.0.0", NextPort());
    ASSERT_FALSE(s.has_value());
    EXPECT_EQ(s.error().code, ErrorCode::PermissionDenied);
    auto c = net::TcpSocket::ConnectLoopback("192.168.0.10", 47900, 100);
    ASSERT_FALSE(c.has_value());
    EXPECT_EQ(c.error().code, ErrorCode::PermissionDenied);
}

TEST(ServerIntegration, SlowClientCausesBoundedDropsNotUnboundedQueueing) {
    Fixture fx;
    std::unique_ptr<net::MessageChannel> ch;
    ASSERT_TRUE(fx.Connect(ch).has_value());
    ASSERT_TRUE(net::RunClientHandshake(*ch, fx.code, "slow", 2000, 2000).has_value());
    ASSERT_TRUE(WaitFor([&] { return fx.server->Stats().state == host::SessionState::Streaming; }));
    // Client never reads: flood with 2 MiB frames until the kernel buffers fill.
    for (std::uint64_t n = 0; n < 200; ++n) {
        auto f = MakeFrame(n, n % 50 == 0);
        f.data.resize(2 * 1024 * 1024);
        fx.server->OfferFrame(std::move(f));
    }
    const auto s = fx.server->Stats();
    EXPECT_LE(s.queueDepth, 3u);                 // bounded
    EXPECT_GT(s.framesDroppedQueueFull, 0u);     // stale frames were dropped...
    EXPECT_GT(fx.keyframes.load(), 0);           // ...and a fresh keyframe requested
}

// Regression test for the WSA 10053 connection failure: when the host waits for
// local consent (> 50 ms select slice), the client must wait out the full
// consent timeout instead of timing out at 50 ms and aborting the socket.
TEST(ServerIntegration, HandshakeSucceedsWhenConsentTakesLongerThanSliceTimeout) {
    Fixture fx(true);
    fx.consentAnswer = true;

    // Build a custom server whose consent prompt takes 300 ms (> 50 ms slice).
    fx.server->Stop();
    HostConfig cfg = fx.config;
    cfg.port = NextPort();
    std::atomic<int> started{0};
    host::StreamServerCallbacks cb;
    cb.consent = [](const std::string&, const std::string&) {
        std::this_thread::sleep_for(300ms);
        return true;
    };
    cb.onStreamingStarted = [&] { ++started; };
    host::StreamServer server(cfg, fx.code, cb);
    server.SetStreamConfig(net::StreamConfigMsg{1, 1280, 720, 30, 6000, 1280, 720});
    ASSERT_TRUE(server.Start().has_value());

    auto sock = net::TcpSocket::ConnectLoopback("127.0.0.1", cfg.port, 2000);
    ASSERT_TRUE(sock.has_value()) << sock.error().Describe();
    net::MessageChannel ch(std::move(*sock));
    auto sc = net::RunClientHandshake(ch, fx.code, "delayed-consent-client", 2000, 5000);
    ASSERT_TRUE(sc.has_value()) << sc.error().Describe();
    ASSERT_TRUE(WaitFor([&] { return server.Stats().state == host::SessionState::Streaming && started.load() == 1; }));

    server.OfferFrame(MakeFrame(0, true));
    auto m = NextNonPing(ch);
    ASSERT_TRUE(m.has_value()) << m.error().Describe();
    EXPECT_EQ(m->header.type, net::MessageType::VideoFrame);
    server.Stop();
}

TEST(ServerIntegration, ReceiveHonorsFullTimeoutAndWakesOnShutdown) {
    Fixture fx;
    std::unique_ptr<net::MessageChannel> ch;
    ASSERT_TRUE(fx.Connect(ch).has_value());

    // Idle peer: Receive(250) must actually wait ~250 ms across 50 ms slices.
    const auto t0 = std::chrono::steady_clock::now();
    auto msg = ch->Receive(250);
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    ASSERT_TRUE(msg.has_value()) << msg.error().Describe();
    EXPECT_FALSE(msg->has_value());
    EXPECT_GE(elapsed, 200ms);

    // Local Shutdown() from another thread must wake a long Receive promptly.
    std::jthread killer([&](std::stop_token) {
        std::this_thread::sleep_for(80ms);
        ch->Shutdown();
    });
    const auto t1 = std::chrono::steady_clock::now();
    auto woken = ch->Receive(5000);
    const auto wakeElapsed = std::chrono::steady_clock::now() - t1;
    ASSERT_FALSE(woken.has_value());
    EXPECT_EQ(woken.error().code, ErrorCode::Closed);
    EXPECT_LT(wakeElapsed, 500ms);
}

TEST(ServerIntegration, GameOnlyLifecycleAndUnauthorizedLaunchRejection) {
    net::WinsockScope wsa;
    HostConfig cfg;
    cfg.port = NextPort();
    cfg.useTls = false;
    cfg.requireConsentPrompt = false;
    auto code = *security::SessionCode::Generate();

    library::GameLibrary lib;
    // Register a dummy existing exe (current test exe itself is an existing .exe, though we never launch it here).
    wchar_t selfPath[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
    library::GameEntry allowed{"allowed-game", "Allowed Game", selfPath, L"", L"", L"", true};
    library::GameEntry disabled{"disabled-game", "Disabled Game", selfPath, L"", L"", L"", false};
    ASSERT_TRUE(lib.AddGame(allowed).has_value());
    ASSERT_TRUE(lib.AddGame(disabled).has_value());

    std::unique_ptr<host::StreamServer> server;
    host::StreamServerCallbacks cb;
    cb.getCatalog = [&] {
        net::GameCatalogMsg msg;
        for (const auto& g : lib.ListAuthorizedPublic()) {
            msg.games.push_back({g.id, g.title, g.artworkPng});
        }
        return msg;
    };
    std::atomic<int> launched{0}, stoppedGame{0};
    cb.onLaunchGame = [&](const std::string& id) {
        auto valid = lib.ValidateLaunchRequest(id);
        if (!valid) {
            server->SendSessionStatus({net::GameSessionState::GameSelection, id, valid.error().message});
            return;
        }
        ++launched;
        server->SendSessionStatus({net::GameSessionState::LaunchingGame, id, "Launching"});
        server->SendSessionStatus({net::GameSessionState::WaitingForGameWindow, id, "Waiting"});
        server->SendSessionStatus({net::GameSessionState::Playing, id, "Playing"});
        server->OfferFrame(MakeFrame(0, true));
    };
    cb.onStopGame = [&] {
        ++stoppedGame;
        server->SendSessionStatus({net::GameSessionState::GameClosed, "", "Closed"});
        server->SendSessionStatus({net::GameSessionState::ReturningToLibrary, "", "Returning"});
        server->SendSessionStatus({net::GameSessionState::GameSelection, "", "Select a game"});
    };

    server = std::make_unique<host::StreamServer>(cfg, code, cb);
    server->SetHostMode(host::HostMode::GameOnly);
    server->SetStreamConfig(net::StreamConfigMsg{1, 1280, 720, 60, 20000, 1280, 720});
    ASSERT_TRUE(server->Start().has_value());

    auto sock = net::TcpSocket::ConnectLoopback("127.0.0.1", cfg.port, 2000);
    ASSERT_TRUE(sock.has_value());
    net::MessageChannel ch(std::move(*sock));
    ASSERT_TRUE(net::RunClientHandshake(ch, code, "r2-client", 2000, 2000).has_value());

    // 1. Expect sanitized catalog containing ONLY allowed-game, then GameSelection status.
    auto catMsg = NextNonPing(ch);
    ASSERT_TRUE(catMsg.has_value());
    ASSERT_EQ(catMsg->header.type, net::MessageType::GameCatalog);
    auto cat = net::DecodeGameCatalog(catMsg->payload);
    ASSERT_TRUE(cat.has_value());
    ASSERT_EQ(cat->games.size(), 1u);
    EXPECT_EQ(cat->games[0].id, "allowed-game");

    auto stMsg = NextNonPing(ch);
    ASSERT_TRUE(stMsg.has_value());
    ASSERT_EQ(stMsg->header.type, net::MessageType::SessionStatus);
    EXPECT_EQ(net::DecodeSessionStatus(stMsg->payload)->state, net::GameSessionState::GameSelection);

    // 2. Unauthorized game request must be rejected and keep client in GameSelection.
    ASSERT_TRUE(ch.Send(net::MessageType::LaunchGameRequest, net::Encode(net::LaunchGameRequestMsg{"disabled-game"})).has_value());
    auto rejMsg = NextNonPing(ch);
    ASSERT_TRUE(rejMsg.has_value());
    ASSERT_EQ(rejMsg->header.type, net::MessageType::SessionStatus);
    EXPECT_EQ(net::DecodeSessionStatus(rejMsg->payload)->state, net::GameSessionState::GameSelection);
    EXPECT_EQ(launched.load(), 0);

    // 3. Authorized game launch progresses through states to Playing + VideoFrame.
    ASSERT_TRUE(ch.Send(net::MessageType::LaunchGameRequest, net::Encode(net::LaunchGameRequestMsg{"allowed-game"})).has_value());
    for (auto expected : {net::GameSessionState::LaunchingGame, net::GameSessionState::WaitingForGameWindow,
                          net::GameSessionState::Playing}) {
        auto m = NextNonPing(ch);
        ASSERT_TRUE(m.has_value());
        ASSERT_EQ(m->header.type, net::MessageType::SessionStatus);
        EXPECT_EQ(net::DecodeSessionStatus(m->payload)->state, expected);
    }
    auto vf = NextNonPing(ch);
    ASSERT_TRUE(vf.has_value());
    EXPECT_EQ(vf->header.type, net::MessageType::VideoFrame);

    // 4. Stopping the game returns cleanly to GameSelection.
    ASSERT_TRUE(ch.Send(net::MessageType::StopGameRequest, net::EncodeU8(0)).has_value());
    for (auto expected : {net::GameSessionState::GameClosed, net::GameSessionState::ReturningToLibrary,
                          net::GameSessionState::GameSelection}) {
        auto m = NextNonPing(ch);
        ASSERT_TRUE(m.has_value());
        ASSERT_EQ(m->header.type, net::MessageType::SessionStatus);
        EXPECT_EQ(net::DecodeSessionStatus(m->payload)->state, expected);
    }
    EXPECT_EQ(stoppedGame.load(), 1);
    server->Stop();
}
