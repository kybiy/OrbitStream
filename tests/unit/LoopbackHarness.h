// Shared loopback harness (R5.4.4, reused by R6.0): real StreamServer + real GameSessionCoordinator with a fake
// game session runner on the Host side, and a TLS control channel + UdpMediaClient on the Client side.
#pragma once

#include <gtest/gtest.h>

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "core/Clock.h"
#include "core/Log.h"
#include "host/GameSessionCoordinator.h"
#include "host/StreamServer.h"
#include "library/GameLibrary.h"
#include "network/Handshake.h"
#include "network/Protocol.h"
#include "network/Socket.h"
#include "network/UdpTransport.h"
#include "security/Crypto.h"
#include "security/Tls.h"

namespace orbit::testing {

using namespace std::chrono_literals;
namespace udp = net::udp;


inline std::vector<std::uint8_t> Bytes(std::size_t n, std::uint8_t seed) {
    std::vector<std::uint8_t> v(n);
    std::uint32_t x = seed * 2654435761u + 11;
    for (auto& b : v) {
        x = x * 1664525u + 1013904223u;
        b = static_cast<std::uint8_t>(x >> 24);
    }
    return v;
}

template <typename F>
inline bool WaitFor(F&& f, int ms) {
    for (int i = 0; i < ms / 5; ++i) {
        if (f()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return f();
}

// ORBITSTREAM_DATA_DIR sandbox for the coordinator's display-recovery file and the captured host.log.
struct DataDirSandbox {
    std::filesystem::path dir;
    explicit DataDirSandbox(const char* name) {
        wchar_t tmp[MAX_PATH]{};
        ::GetTempPathW(MAX_PATH, tmp);
        dir = std::filesystem::path(tmp) / "orbit-r544" / (std::string(name) + "-" + std::to_string(::GetCurrentProcessId()));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
        ::SetEnvironmentVariableW(L"ORBITSTREAM_DATA_DIR", dir.wstring().c_str());
    }
    ~DataDirSandbox() {
        ::SetEnvironmentVariableW(L"ORBITSTREAM_DATA_DIR", nullptr);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

inline std::string ReadFile(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// ---- Host: real StreamServer + real GameSessionCoordinator, fake game session ----------------------------
struct CoordHost {
    std::shared_ptr<security::TlsIdentity> id;
    std::array<std::uint8_t, 32> fp{};
    security::SessionCode code;
    HostConfig cfg;
    std::unique_ptr<host::StreamServer> server;
    std::shared_ptr<library::GameLibrary> lib = std::make_shared<library::GameLibrary>();
    std::mutex libMutex;
    std::unique_ptr<host::GameSessionCoordinator> coord;
    std::atomic<bool> keyPending{false};
    std::atomic<int> sessionsStarted{0}, gamesClosed{0}, framesOffered{0};
    std::chrono::milliseconds closeDelay{200};

    // R7.0: tweak adjusts the Host config before the server is built (e.g. short UDP re-probe intervals).
    explicit CoordHost(std::uint16_t port, const std::function<void(HostConfig&)>& tweak = {}) : code(*security::SessionCode::Generate()) {
        id = *security::TlsIdentity::CreateSelfSigned();
        fp = id->FingerprintBytes();
        cfg.bindAddress = "127.0.0.1";
        cfg.port = port;
        cfg.useTls = true;
        cfg.allowLan = false;
        cfg.requireConsentPrompt = false;
        cfg.allowRemoteInput = true;
        cfg.udpMedia = true;
        cfg.udpFec = true;
        cfg.udpNack = true;
        if (tweak) tweak(cfg);
        host::StreamServerCallbacks cb;  // wired exactly like src/host/main.cpp
        cb.onStreamingStarted = [this] { if (coord) coord->OnClientConnected(); };
        cb.onStreamingStopped = [this] { if (coord) coord->OnClientDisconnected(); };
        cb.onKeyframeRequested = [this] {
            keyPending = true;
            if (coord) coord->RequestKeyframe();
        };
        cb.onLaunchGame = [this](const std::string& gid) { if (coord) coord->RequestLaunchGame(gid); };
        cb.onStopGame = [this] { if (coord) coord->RequestStopGame(); };
        cb.onClientPreferences = [this](const net::ClientPreferencesMsg& p) { if (coord) coord->SetClientPreferences(p); };  // R7.0
        cb.onClientCodecCaps = [this](const net::CodecCapsMsg& c) { if (coord) coord->SetClientCodecCaps(c); };  // R7.0
        cb.onCloseGameAndDisconnect = [this] { if (coord) (void)coord->RequestCloseGameAndDisconnect(); };
        cb.onInputEvent = [this](const net::InputEventMsg& ev) { if (coord) coord->OnRemoteInput(ev); };
        cb.onGamepadState = [this](const net::GamepadStateV2Msg& gp) { if (coord) coord->OnRemoteGamepad(gp); };
        cb.onGamepadMalformed = [this] { if (coord) coord->OnGamepadMalformed(); };
        cb.onClientGamepadSupport = [this](bool on) { if (coord) coord->OnClientGamepadSupport(on); };
        server = std::make_unique<host::StreamServer>(cfg, code, cb);
        server->SetHostMode(host::HostMode::GameOnly);
        server->SetTlsIdentity(id);
        net::StreamConfigMsg sc;
        sc.codec = 1;
        sc.width = 1280;
        sc.height = 720;
        sc.fps = 60;
        sc.bitrateKbps = 8000;
        server->SetStreamConfig(sc);
        coord = std::make_unique<host::GameSessionCoordinator>(cfg, *server, lib, libMutex);
        coord->SetSessionRunnerForTesting([this](std::stop_token st, const std::string&) { RunFakeGame(st); });
    }

    // 60 fps video (IDR on request) + 20 ms Opus-sized audio until stopped, then the delayed "game close".
    void RunFakeGame(std::stop_token st) {
        ++sessionsStarted;
        std::uint64_t n = 1;
        std::uint32_t audioSeq = 0;
        keyPending = true;
        while (!st.stop_requested()) {
            const bool key = keyPending.exchange(false);
            encoder::EncodedFrame f;
            f.data = Bytes(key ? 60'000 : 9'000, static_cast<std::uint8_t>(n));
            f.keyframe = key;
            f.frameNumber = n++;
            f.captureUs = NowUs();
            server->OfferFrame(std::move(f));
            ++framesOffered;
            host::OutboundAudioFrame a;
            a.sequence = audioSeq++;
            a.timestampUs = NowUs();
            a.data = Bytes(160, static_cast<std::uint8_t>(audioSeq));
            server->OfferAudioFrame(std::move(a));
            std::this_thread::sleep_for(16ms);
        }
        std::this_thread::sleep_for(closeDelay);  // WM_CLOSE wait / TerminateProcess stand-in
        ++gamesClosed;
    }

    void Shutdown() {
        if (coord) coord->Shutdown();
        if (server) server->Stop();
        coord.reset();
        server.reset();
    }
    ~CoordHost() { Shutdown(); }
};

// ---- Client: TLS control channel + UdpMediaClient, like the real client's session ------------------------
struct Peer {
    std::unique_ptr<net::MessageChannel> ch;
    std::jthread rx;
    std::mutex mu;
    std::optional<net::UdpOfferMsg> offer;
    std::atomic<bool> closed{false}, gotDisconnect{false};
    std::atomic<int> delivered{0}, keyDelivered{0}, audio{0}, tcpVideo{0};
    std::atomic<int> udpOffers{0};
    std::atomic<int> disconnectReason{-1};  // R7.0: payload of the Host's Disconnect (net::DisconnectReason)
    // R6.0: every other host message (GamepadRumble, GamepadHostStatus, InputStatus, ...) for tests that need it.
    std::function<void(const net::Message&)> onOther;
    std::unique_ptr<udp::UdpMediaClient> udpc;  // declared last: stopped first

    bool Connect(const CoordHost& h, const std::string& name) {
        auto raw = net::TcpSocket::Connect("127.0.0.1", h.cfg.port, 3000, false);
        if (!raw) return false;
        return ConnectOver(h, name, std::make_unique<net::TcpSocket>(std::move(*raw)));
    }
    // R8.0: the same client over any byte stream (e.g. the punched reliable UDP stream: no TCP socket at all).
    bool ConnectOver(const CoordHost& h, const std::string& name, std::unique_ptr<net::ByteStream> stream) {
        auto tls = security::TlsChannel::Connect(std::move(stream), h.fp, 8000);
        if (!tls) return false;
        ch = std::make_unique<net::MessageChannel>(std::move(*tls));
        if (!net::RunClientHandshake(*ch, h.code, name, 5000, 5000)) return false;
        rx = std::jthread([this](std::stop_token st) {
            std::int64_t nextStats = NowUs();
            while (!st.stop_requested()) {
                auto m = ch->Receive(20);
                if (!m) {
                    closed = true;
                    return;
                }
                if (NowUs() >= nextStats) {  // the host's video-liveness watchdog wants progress reports
                    net::ClientStatsMsg s;
                    s.receivedFpsX100 = 6000;
                    (void)ch->Send(net::MessageType::ClientStats, net::Encode(s));
                    nextStats = NowUs() + 500'000;
                }
                if (!*m) continue;
                switch ((*m)->header.type) {
                    case net::MessageType::UdpOffer:
                        if (auto o = net::DecodeUdpOffer((*m)->payload)) {
                            std::lock_guard lock(mu);
                            offer = *o;
                        }
                        ++udpOffers;
                        break;
                    case net::MessageType::VideoFrame: ++tcpVideo; break;
                    case net::MessageType::Ping: (void)ch->Send(net::MessageType::Pong, (*m)->payload); break;
                    case net::MessageType::Disconnect:
                        if (auto r = net::DecodeU8((*m)->payload, 255)) disconnectReason = *r;
                        gotDisconnect = true;
                        closed = true;
                        return;
                    default:
                        if (onOther) onOther(**m);
                        break;
                }
            }
        });
        return true;
    }

    bool SendPrefs(std::uint8_t flags) {
        net::ClientPreferencesMsg p;
        p.preferredCodec = 1;
        p.flags = flags;
        return ch->Send(net::MessageType::ClientPreferences, net::Encode(p)).has_value();
    }

    std::function<std::unique_ptr<udp::UdpSocket>()> directMedia;  // R8.0: UDP-GCM on the punched socket
    std::string udpHostAddress = "127.0.0.1";
    std::uint16_t directPort = 0;
    bool ActivateUdp(CoordHost& h, std::uint8_t extraFlags = 0) {
        if (!SendPrefs(net::kPrefFlagUdpMedia | net::kPrefFlagUdpV2 | extraFlags)) return false;
        std::optional<net::UdpOfferMsg> o;
        if (!WaitFor([&] {
                std::lock_guard lock(mu);
                o = offer;
                return o.has_value();
            }, 3000)) {
            return false;
        }
        udp::UdpMediaClient::Callbacks cb;
        cb.onVideo = [this](std::vector<std::uint8_t>, bool key) {
            ++delivered;
            if (key) ++keyDelivered;
        };
        cb.onAudio = [this](std::span<const std::uint8_t>) { ++audio; };
        auto* c = ch.get();
        cb.onVideoLoss = [c] {
            (void)c->Send(net::MessageType::KeyframeRequest, net::EncodeU8(static_cast<std::uint8_t>(net::KeyframeReason::FramesDropped)));
        };
        udp::ReassemblyLimits lim;
        lim.startAwaitingKeyframe = true;
        lim.nackEnabled = true;
        if (directMedia) o->port = directPort;
        auto client = udp::UdpMediaClient::Create(udpHostAddress, *o, std::move(cb), lim, directMedia ? directMedia() : nullptr);
        security::SecureZero(o->key.data(), o->key.size());
        if (!client || !(*client)->Probe(1500)) return false;
        (*client)->ActivateVideo(NowUs());
        udpc = std::move(*client);
        (void)ch->Send(net::MessageType::UdpStatus, net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Active, {}}));
        return WaitFor([&] { return h.server->Stats().transport == net::UdpTransportState::UdpActive; }, 3000);
    }

    bool Launch() { return ch->Send(net::MessageType::LaunchGameRequest, net::Encode(net::LaunchGameRequestMsg{"r544-fake-game"})).has_value(); }
    bool CloseGameAndDisconnect() {
        return ch->Send(net::MessageType::StopGameRequest, net::EncodeU8(net::kStopGameAndDisconnect)).has_value();
    }

    // Client-side teardown in the same order as src/client/main.cpp: stop receiving, tell the host (graceful),
    // shut the channel, join the receiver, then stop the UDP client.
    void Close(bool graceful) {
        if (ch && graceful && !closed.load()) {
            (void)ch->Send(net::MessageType::Disconnect, net::EncodeU8(static_cast<std::uint8_t>(net::DisconnectReason::ClientClosed)));
        }
        if (rx.joinable()) {
            rx.request_stop();
            if (ch) ch->Shutdown();
            rx.join();
        }
        if (udpc) udpc->Stop();
        udpc.reset();
    }
    ~Peer() { Close(false); }
};

// One full session: connect, UDP-GCM active, launch the fake game, wait for UDP video + audio.
inline void StartStreaming(CoordHost& h, Peer& c, const std::string& name, int minFrames = 20) {
    ASSERT_TRUE(c.Connect(h, name));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 3000));
    ASSERT_TRUE(c.ActivateUdp(h));
    ASSERT_TRUE(c.Launch());
    ASSERT_TRUE(WaitFor([&] { return c.delivered.load() >= minFrames && c.audio.load() >= 5; }, 5000))
        << "delivered=" << c.delivered.load() << " audio=" << c.audio.load();
}

inline bool BackToListening(CoordHost& h, int ms = 4000) {
    return WaitFor([&] {
        return h.server->Stats().state == host::SessionState::Listening &&
               h.coord->CurrentWorkerStage() == host::WorkerStage::Idle;
    }, ms);
}

}  // namespace orbit::testing
