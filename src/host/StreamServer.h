#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "core/BoundedQueue.h"
#include "core/CodecNegotiation.h"
#include "core/Config.h"
#include "core/Stats.h"
#include "encoder/VideoEncoder.h"
#include "network/KeyframeGate.h"
#include "network/NetworkMetrics.h"
#include "network/SendScheduler.h"
#include "network/UdpTransport.h"
#include "network/Socket.h"
#include "network/VideoQueue.h"
#include "security/AuthGuard.h"
#include "security/Crypto.h"
#include "security/PairedDevices.h"
#include "host/ConnectionReport.h"
#include "security/Tls.h"

namespace orbit::host {

enum class SessionState { Listening, Handshaking, Streaming, Stopped };
[[nodiscard]] std::string_view ToString(SessionState s) noexcept;

struct ServerStatsSnapshot {
    SessionState state = SessionState::Stopped;
    std::string clientName;
    std::string peer;
    double sentFps = 0;
    double sentKbps = 0;
    std::size_t queueDepth = 0;
    std::uint64_t framesSent = 0;
    std::uint64_t framesDroppedQueueFull = 0;
    std::uint64_t framesDroppedStale = 0;
    std::uint64_t framesDiscardedAwaitingKeyframe = 0;
    std::uint64_t keyframeRequests = 0;
    std::uint64_t rejectedInputEvents = 0;
    double rttMs = 0;
    double networkJitterMs = 0;
    double lastSendMs = 0;
    double avgQueueWaitMs = 0;
    double oldestQueuedFrameAgeMs = 0;
    std::uint64_t slowSendCount = 0;
    std::string tlsProtocolVersion;
    net::ClientStatsMsg client{};  // last report from the client
    std::uint32_t authFailures = 0;
    // R5.3 media transport
    net::UdpTransportState transport = net::UdpTransportState::TcpOnly;
    net::UdpFallbackReason lastFallbackReason = net::UdpFallbackReason::None;
    std::uint64_t udpFallbacks = 0;
    std::uint64_t udpRecoveries = 0;  // R7.0: re-probes that promoted media back to UDP-GCM
    std::uint64_t udpReprobes = 0;    // R7.0: re-probes started after a fallback
    net::udp::MediaCounters udp{};
    // R8.0
    bool directP2p = false;
    std::size_t udpPayloadBudget = net::udp::kMaxPlaintext;
    std::string natType;
};

enum class HostMode : std::uint8_t { DesktopDiagnostic = 0, GameOnly = 1 };

struct OutboundAudioFrame {
    std::uint32_t sequence = 0;
    std::int64_t timestampUs = 0;
    std::vector<std::uint8_t> data;
};

struct StreamServerCallbacks {
    // Local-user consent for an authenticated client. Return true to allow.
    std::function<bool(const std::string& clientName, const std::string& peer)> consent;
    // Session lifecycle: start/stop the capture-encode pipeline here.
    std::function<void()> onStreamingStarted;
    std::function<void()> onStreamingStopped;
    std::function<void()> onKeyframeRequested;

    // R2 game-only callbacks (optional; used when HostMode::GameOnly).
    std::function<net::GameCatalogMsg()> getCatalog;
    std::function<void(const std::string& gameId)> onLaunchGame;
    std::function<void()> onStopGame;
    std::function<void()> onCloseGameAndDisconnect;  // R5.2: explicit authenticated close-game + disconnect
    std::function<void(const net::InputEventMsg&)> onInputEvent;
    std::function<void(const net::ClientPreferencesMsg&)> onClientPreferences;  // R4
    std::function<void(const net::CodecCapsMsg&)> onClientCodecCaps;  // R7.0 codec negotiation
    // R6.0: decoded + validated GamepadState (v2 or legacy). onGamepadMalformed: payload rejected by the decoder.
    std::function<void(const net::GamepadStateV2Msg&)> onGamepadState;
    std::function<void()> onGamepadMalformed;
    // R6.0: the client advertised kPrefFlagGamepad (true) or a new session / non-gamepad client began (false).
    std::function<void(bool)> onClientGamepadSupport;
};

// Loopback-only listener that serves one authenticated client at a time.
class StreamServer {
public:
    StreamServer(const HostConfig& config, security::SessionCode code, StreamServerCallbacks callbacks);
    ~StreamServer();
    StreamServer(const StreamServer&) = delete;
    StreamServer& operator=(const StreamServer&) = delete;

    [[nodiscard]] Status Start();
    void Stop();
    // R8.0: serve a Direct-P2P client over an already punched, reliable UDP stream (same path as TCP: TLS + pairing).
    struct DirectMediaOptions {
        std::function<std::unique_ptr<net::udp::UdpSocket>()> socketFactory;  // UDP-GCM on the SAME punched socket
        std::size_t payloadBudget = net::udp::kMaxPlaintext;                    // 1164, or 1380 after the MTU probe
        std::string natType;                                                     // "Cone NAT" / "NAT simetrico" / ""
    };
    [[nodiscard]] Status ServeDirectStream(std::unique_ptr<net::ByteStream> stream, std::string peer, DirectMediaOptions media = {});
    // R7.0: codecs NVENC lists on this GPU (probed once at Host start; tests set it directly). H.264 is always kept.
    void SetHostEncodeMask(std::uint8_t mask) noexcept { hostEncodeMask_ = static_cast<std::uint8_t>(mask | kCodecMaskH264); }
    [[nodiscard]] std::uint8_t HostEncodeMask() const noexcept { return hostEncodeMask_.load(); }

    // Called from the encoder / audio threads for every encoded packet.
    void OfferFrame(encoder::EncodedFrame&& frame);
    void OfferAudioFrame(OutboundAudioFrame&& audio);
    void SendGameCatalog(const net::GameCatalogMsg& catalog);
    void SendSessionStatus(const net::SessionStatusMsg& status);
    void SendAudioConfig(const net::AudioConfigMsg& cfg);
    void SendInputStatus(const net::InputStatusMsg& status);
    void SendInputDiagnostics(const net::InputDiagnosticsMsg& diag);  // R4
    // R6.0: only to clients that advertised kPrefFlagGamepad (older clients would reject these message types).
    void SendGamepadRumble(const net::GamepadRumbleMsg& rumble);
    void SendGamepadHostStatus(const net::GamepadHostStatusMsg& status);
    [[nodiscard]] bool ClientSupportsGamepad() const noexcept { return clientGamepad_.load(); }
    void ResetVideoGate();

    void SetHostMode(HostMode mode) noexcept { hostMode_ = mode; }
    [[nodiscard]] HostMode Mode() const noexcept { return hostMode_; }
    void SetTlsIdentity(std::shared_ptr<security::TlsIdentity> id) { tlsIdentity_ = std::move(id); }
    // savePath: where issued/updated device credentials are persisted (none = memory only, e.g. tests).
    void SetPairedDevices(std::shared_ptr<security::PairedDevices> pd, std::filesystem::path savePath = {}) {
        pairedDevices_ = std::move(pd);
        pairedDevicesPath_ = std::move(savePath);
    }
    void SetStreamConfig(const net::StreamConfigMsg& cfg);
    void SendStreamConfig(const net::StreamConfigMsg& cfg);
    void DisconnectClient();  // manual termination by the local user
    // New pairing code (host UI "New code"); restarts its expiry. Paired devices are unaffected.
    void RotatePairingCode(security::SessionCode code);
    // Seconds until the pairing code expires (-1 = no expiry, 0 = expired).
    [[nodiscard]] std::int64_t PairingCodeSecondsLeft() const;
    [[nodiscard]] ServerStatsSnapshot Stats();
    [[nodiscard]] ConnectionReport Connections() const;

private:
    void AcceptLoop(std::stop_token stop);
    void RunSession(std::stop_token stop, std::unique_ptr<net::ByteStream> transport, std::string peer);
    void SendLoop(std::stop_token stop, net::MessageChannel& channel);
    // R5.3 UDP media (session thread only, except Udp() and the atomics)
    std::shared_ptr<net::udp::UdpMediaServer> Udp();
    void OfferUdp();
    void StopUdp(net::UdpTransportState next, net::UdpFallbackReason reason, bool notifyClient);

    HostConfig config_;
    mutable std::mutex codeMutex_;
    mutable std::mutex reportMutex_;
    ConnectionReport report_;
    void NoteConnection(const std::string& peer, std::string result, bool ok, bool counted = true);
    security::SessionCode code_;
    std::int64_t codeIssuedUs_ = 0;
    StreamServerCallbacks callbacks_;
    security::AuthGuard guard_;
    net::TcpSocket listener_;
    HostMode hostMode_ = HostMode::DesktopDiagnostic;
    std::shared_ptr<security::TlsIdentity> tlsIdentity_;
    std::shared_ptr<security::PairedDevices> pairedDevices_;
    std::filesystem::path pairedDevicesPath_;

    std::mutex mutex_;  // protects the fields below
    net::StreamConfigMsg streamConfig_{};
    std::string clientName_, peer_, tlsProtocolVersion_, sendFailReason_;
    net::ClientStatsMsg clientStats_{};
    net::MessageChannel* activeChannel_ = nullptr;
    net::RttJitterEstimator rttJitter_;

    std::atomic<SessionState> state_{SessionState::Stopped};
    net::PrioritySendScheduler<OutboundAudioFrame, std::shared_ptr<encoder::EncodedFrame>> scheduler_{3, 120'000, 300'000, 16, 64};
    RateMeter sentRate_, sentBytes_;
    TimingMeter queueWaitMs_;
    std::atomic<std::uint64_t> framesSent_{0}, keyframeRequests_{0}, rejectedInput_{0}, slowSendCount_{0};
    std::atomic<std::int64_t> rttUs_{0}, lastSendUs_{0};
    std::atomic<bool> kickRequested_{false};

    std::mutex udpMutex_;
    std::shared_ptr<net::udp::UdpMediaServer> udp_;
    std::atomic<bool> udpActive_{false}, udpSendFailed_{false}, sessionTls_{false};
    std::atomic<net::UdpTransportState> transport_{net::UdpTransportState::TcpOnly};
    std::atomic<net::UdpFallbackReason> lastFallback_{net::UdpFallbackReason::None};
    std::atomic<std::uint64_t> udpFallbacks_{0};
    // R7.0 self-healing UDP (session thread, except the counters).
    std::atomic<std::uint64_t> udpRecoveries_{0}, udpReprobes_{0};
    DirectMediaOptions directMedia_;  // set per Direct-P2P session (empty for TCP sessions)
    std::atomic<std::size_t> udpPayloadBudget_{net::udp::kMaxPlaintext};
    std::atomic<bool> directP2p_{false};
    std::atomic<bool> reprobing_{false};      // the current offer is a re-probe after a fallback
    std::atomic<bool> clientWantsUdp_{false};  // last ClientPreferences asked for UDP media
    std::atomic<std::int64_t> nextReprobeUs_{0}, probeDeadlineUs_{0};
    std::atomic<int> reprobeAttempt_{0};
    void ScheduleReprobe();
    std::atomic<bool> clientUdpV2_{false};  // R5.4: client advertised kPrefFlagUdpV2
    std::atomic<std::uint8_t> hostEncodeMask_{kCodecMaskH264};  // R7.0: NVENC codecs this GPU lists
    bool codecCapsSent_ = false;                                // R7.0: per session (session thread)
    std::atomic<bool> clientGamepad_{false};  // R6.0: client advertised kPrefFlagGamepad
    std::atomic<std::uint64_t> malformedGamepad_{0};
    void ApplyPacing();

    std::jthread sessionThread_;
    std::jthread acceptThread_;  // declared last: stopped/joined first
};

}  // namespace orbit::host
