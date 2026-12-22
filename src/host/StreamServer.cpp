#include "host/StreamServer.h"

#include <algorithm>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <optional>

#include "core/Clock.h"
#include "core/Log.h"
#include "network/Handshake.h"
#include "network/UdpResilience.h"
#include "platform/Win32.h"

namespace orbit::host {

using namespace std::chrono_literals;

std::string_view ToString(SessionState s) noexcept {
    switch (s) {
        case SessionState::Listening: return "listening";
        case SessionState::Handshaking: return "authenticating";
        case SessionState::Streaming: return "streaming";
        case SessionState::Stopped: return "stopped";
    }
    return "?";
}

StreamServer::StreamServer(const HostConfig& config, security::SessionCode code, StreamServerCallbacks callbacks)
    : config_(config),
      code_(std::move(code)),
      codeIssuedUs_(NowUs()),
      callbacks_(std::move(callbacks)),
      guard_(config.maxAuthFailures, static_cast<std::int64_t>(config.authLockoutSeconds) * 1'000'000) {}

StreamServer::~StreamServer() { Stop(); }

Status StreamServer::Start() {
    ORBIT_TRY(config_.Validate());
    if (config_.useTls && !tlsIdentity_) {
        auto certPath = security::TlsIdentity::DefaultHostCertPath();
        if (!certPath) return std::unexpected(certPath.error());
        auto id = security::TlsIdentity::LoadOrCreatePersistent(*certPath);
        if (!id) return std::unexpected(id.error());
        tlsIdentity_ = std::move(*id);
    }
    auto listener = net::TcpSocket::Listen(config_.bindAddress, config_.port, config_.allowLan);
    if (!listener) return std::unexpected(listener.error());
    listener_ = std::move(*listener);
    state_ = SessionState::Listening;
    acceptThread_ = std::jthread([this](std::stop_token st) { AcceptLoop(st); });
    ORBIT_LOG_INFO("server", "listening on {}:{} (lan={}, tls={})", config_.bindAddress, config_.port,
                   config_.allowLan ? "on" : "off", config_.useTls ? "on" : "off");
    return Ok();
}

void StreamServer::Stop() {
    if (acceptThread_.joinable()) {
        acceptThread_.request_stop();
        acceptThread_.join();
    }
    if (sessionThread_.joinable()) {
        sessionThread_.request_stop();
        sessionThread_.join();
    }
    listener_.Close();
    state_ = SessionState::Stopped;
}

void StreamServer::SetStreamConfig(const net::StreamConfigMsg& cfg) {
    {
        std::lock_guard lock(mutex_);
        streamConfig_ = cfg;
    }
    ApplyPacing();
}

void StreamServer::ApplyPacing() {
    net::udp::PaceConfig pc;
    {
        std::lock_guard lock(mutex_);
        if (streamConfig_.bitrateKbps) pc.bitrateKbps = streamConfig_.bitrateKbps;
        if (streamConfig_.fps) pc.fps = streamConfig_.fps;
    }
    scheduler_.SetVideoCapacity(pc.fps >= 90 ? 6 : 3);  // R8.1: ~50 ms of video at any frame rate
    if (auto u = Udp()) u->SetPacing(pc);
}

void StreamServer::SendStreamConfig(const net::StreamConfigMsg& cfg) {
    {
        std::lock_guard lock(mutex_);
        streamConfig_ = cfg;
    }
    ApplyPacing();  // ABR bitrate changes re-tune the UDP pacer
    if (state_.load() == SessionState::Streaming) {
        (void)scheduler_.OfferControl(net::MessageType::StreamConfig, net::Encode(cfg), NowUs());
    }
}

void StreamServer::AcceptLoop(std::stop_token stop) {
    platform::SetCurrentThreadName(L"orbit-accept");
    std::map<std::string, std::deque<std::int64_t>> connWindows;
    while (!stop.stop_requested()) {
        std::string peer;
        auto accepted = listener_.Accept(250, peer, config_.allowLan);
        if (!accepted) {
            ORBIT_LOG_WARN("server", "accept: {}", accepted.error().Describe());
            std::this_thread::sleep_for(100ms);
            continue;
        }
        if (!*accepted) continue;
        // Per-IP connection rate limit (max 20 TCP accepts per 10 seconds per IP).
        const auto colon = peer.rfind(':');
        const std::string peerIp = colon == std::string::npos ? peer : peer.substr(0, colon);
        const std::int64_t now = NowUs();
        auto& q = connWindows[peerIp];
        while (!q.empty() && now - q.front() > 10'000'000) q.pop_front();
        if (q.size() >= 20) {
            ORBIT_LOG_WARN("server", "rate-limited connection flood from {}", peer);
            NoteConnection(peer, "refused: too many connections in 10 s", false);
            continue;
        }
        q.push_back(now);

        const auto state = state_.load();
        if (state == SessionState::Streaming || state == SessionState::Handshaking) {
            ORBIT_LOG_WARN("server", "refused connection from {}: a session is already active", peer);
            NoteConnection(peer, "refused: a session is already active", false);
            continue;  // socket closed by destructor
        }
        if (sessionThread_.joinable()) sessionThread_.join();  // previous session already finished
        directMedia_ = {};  // a TCP session never inherits a Direct-P2P media socket
        directP2p_ = false;
        udpPayloadBudget_ = net::udp::kMaxPlaintext;
        state_ = SessionState::Handshaking;
        ORBIT_LOG_INFO("server", "connection from {}", peer);
        {
            std::lock_guard lock(reportMutex_);
            ++report_.attempts;
        }
        NoteConnection(peer, "TCP connected; negotiating TLS", true, false);
        sessionThread_ = std::jthread([this, sock = std::move(**accepted), peer](std::stop_token st) mutable {
            RunSession(st, std::make_unique<net::TcpSocket>(std::move(sock)), peer);
        });
    }
}

Status StreamServer::ServeDirectStream(std::unique_ptr<net::ByteStream> stream, std::string peer, DirectMediaOptions media) {
    // R8.0 Direct P2P: the punched-UDP reliable stream enters exactly the TCP session path (TLS, pairing, control).
    const auto state = state_.load();
    if (state == SessionState::Streaming || state == SessionState::Handshaking) {
        NoteConnection(peer, "refused: a session is already active", false);
        return MakeError(ErrorCode::Unavailable, "a session is already active");
    }
    if (sessionThread_.joinable()) sessionThread_.join();
    udpPayloadBudget_ = media.payloadBudget == net::udp::kMaxDirectPlaintext ? net::udp::kMaxDirectPlaintext : net::udp::kMaxPlaintext;
    directMedia_ = std::move(media);
    directP2p_ = true;
    state_ = SessionState::Handshaking;
    ORBIT_LOG_INFO("server", "direct P2P connection from {}", peer);
    {
        std::lock_guard lock(reportMutex_);
        ++report_.attempts;
    }
    NoteConnection(peer, "Direct P2P (UDP) connected; negotiating TLS", true, false);
    sessionThread_ = std::jthread([this, s = std::move(stream), peer](std::stop_token st) mutable { RunSession(st, std::move(s), peer); });
    return Ok();
}

void StreamServer::RunSession(std::stop_token stop, std::unique_ptr<net::ByteStream> transport, std::string peer) {
    platform::SetCurrentThreadName(L"orbit-session");
    std::unique_ptr<net::MessageChannel> channelPtr;
    std::string negotiatedTlsProto;
    if (config_.useTls) {
        if (!tlsIdentity_) {
            ORBIT_LOG_ERROR("server", "TLS enabled without identity; closing connection from {}", peer);
            state_ = SessionState::Listening;
            return;
        }
        auto tls = security::TlsChannel::Accept(std::move(transport), *tlsIdentity_, 5000, stop);
        if (!tls) {
            ORBIT_LOG_WARN("server", "TLS handshake from {} failed: {}", peer, tls.error().Describe());
            NoteConnection(peer, "TLS negotiation failed: " + tls.error().message, false);
            state_ = SessionState::Listening;
            return;
        }
        negotiatedTlsProto = (*tls)->ProtocolVersionName();
        channelPtr = std::make_unique<net::MessageChannel>(std::move(*tls));
    } else {
        negotiatedTlsProto = "Plaintext (loopback diagnostic)";
        channelPtr = std::make_unique<net::MessageChannel>(std::move(transport));
    }
    net::MessageChannel& channel = *channelPtr;
    // During the handshake a stop must interrupt blocking reads immediately.
    auto onStop = std::make_optional<std::stop_callback<std::function<void()>>>(stop, [&channel] { channel.Shutdown(); });

    net::HostHandshakeContext ctx;
    security::SessionCode codeCopy = [&] {
        std::lock_guard lock(codeMutex_);
        return code_;
    }();
    ctx.code = &codeCopy;
    ctx.guard = &guard_;
    ctx.codeUsable = [this] { return PairingCodeSecondsLeft() != 0; };
    if (pairedDevices_) {
        auto devices = pairedDevices_;
        ctx.deviceSecret = [devices](const security::DeviceId& id) { return devices->ActiveSecret(id, security::UnixNow()); };
        if (config_.useTls && tlsIdentity_) {  // device secrets only ever travel inside TLS
            const std::string fp = tlsIdentity_->FingerprintHex();
            ctx.issueDevice = [devices, fp, path = pairedDevicesPath_](const std::string& name) -> Result<net::DeviceGrantMsg> {
                auto issued = devices->Issue(name, fp, security::UnixNow());
                if (!issued) return std::unexpected(issued.error());
                if (!path.empty()) {
                    if (auto st = devices->Save(path); !st) ORBIT_LOG_WARN("server", "cannot save paired devices: {}", st.error().Describe());
                }
                net::DeviceGrantMsg g{issued->id, issued->secret, issued->expiresUnix};
                security::SecureZero(issued->secret.data(), issued->secret.size());
                return g;
            };
        }
    }
    ctx.consent = config_.requireConsentPrompt ? callbacks_.consent : nullptr;
    ctx.peer = peer;
    {
        std::lock_guard lock(mutex_);
        ctx.streamConfig = streamConfig_;
    }
    auto outcome = net::RunHostHandshake(channel, ctx);
    onStop.reset();  // from now on the loop below notices stop requests and says goodbye first
    if (!outcome) {
        ORBIT_LOG_WARN("server", "session from {} rejected: {}", peer, outcome.error().Describe());
        NoteConnection(peer, outcome.error().code == ErrorCode::Closed ? std::string("closed after TLS (connection test or client left)")
                                                                      : "rejected: " + outcome.error().message,
                       outcome.error().code == ErrorCode::Closed, outcome.error().code != ErrorCode::Closed);
        state_ = SessionState::Listening;
        return;
    }
    if (pairedDevices_ && !outcome->pairedWithCode && !outcome->deviceIdHex.empty()) {
        if (auto raw = security::HexDecode(outcome->deviceIdHex); raw && raw->size() == 16) {
            security::DeviceId id{};
            std::copy(raw->begin(), raw->end(), id.begin());
            pairedDevices_->Touch(id, security::UnixNow());  // sliding expiry
            if (!pairedDevicesPath_.empty()) (void)pairedDevices_->Save(pairedDevicesPath_);
        }
    }
    {
        std::lock_guard lock(mutex_);
        clientName_ = outcome->clientName;
        peer_ = peer;
        tlsProtocolVersion_ = negotiatedTlsProto;
        sendFailReason_.clear();
        lastSendUs_ = 0;
        framesSent_ = 0;
        keyframeRequests_ = 0;
        rejectedInput_ = 0;
        slowSendCount_ = 0;
        rttUs_ = 0;
        rttJitter_.Reset();
        clientStats_ = {};
        activeChannel_ = &channel;
    }
    scheduler_.ResetSession();
    kickRequested_ = false;
    sessionTls_ = config_.useTls;
    udpActive_ = false;
    udpSendFailed_ = false;
    clientUdpV2_ = false;
    clientGamepad_ = false;
    malformedGamepad_ = 0;
    codecCapsSent_ = false;  // R7.0
    transport_ = net::UdpTransportState::TcpOnly;
    lastFallback_ = net::UdpFallbackReason::None;
    udpFallbacks_ = 0;
    udpRecoveries_ = 0;
    udpReprobes_ = 0;
    reprobing_ = false;
    clientWantsUdp_ = false;
    nextReprobeUs_ = 0;
    probeDeadlineUs_ = 0;
    reprobeAttempt_ = 0;
    NoteConnection(peer, "authenticated; streaming to '" + outcome->clientName + "'", true);  // before the state flips (no extra delay before onStreamingStarted)
    state_ = SessionState::Streaming;
    ORBIT_LOG_INFO("server", "streaming to client='{}' peer={}", outcome->clientName, peer);
    if (hostMode_ == HostMode::GameOnly) {
        if (callbacks_.getCatalog) (void)channel.Send(net::MessageType::GameCatalog, net::Encode(callbacks_.getCatalog()));
        (void)channel.Send(net::MessageType::SessionStatus,
                           net::Encode(net::SessionStatusMsg{net::GameSessionState::GameSelection, "", "Select a game"}));
    }
    if (callbacks_.onStreamingStarted) callbacks_.onStreamingStarted();

    std::jthread sender([this, &channel](std::stop_token st) { SendLoop(st, channel); });

    net::DisconnectReason reason = net::DisconnectReason::Normal;
    std::string why = "client disconnected";
    std::int64_t lastRx = NowUs(), nextPing = NowUs();
    std::uint32_t pingId = 0;
    // R5.4 video-liveness watchdog: expected = frames we sent over UDP, progress = ClientStats received fps > 0.
    net::udp::VideoLivenessWatchdog videoWatch({net::kHostVideoStallWindowUs, 20, 1'000'000});  // R7.0: 3.5 -> 6 s (UdpResilience.h)
    std::uint64_t udpVideoSentMark = 0;
    while (!stop.stop_requested()) {
        auto msg = channel.Receive(200);
        const std::int64_t now = NowUs();
        if (!msg) {
            why = msg.error().Describe();
            reason = msg.error().code == ErrorCode::ProtocolError ? net::DisconnectReason::ProtocolError
                                                                  : net::DisconnectReason::Normal;
            break;
        }
        if (*msg) {
            lastRx = now;
            const auto& m = **msg;
            bool end = false;
            switch (m.header.type) {
                case net::MessageType::Ping:
                    if (auto p = net::DecodePing(m.payload)) (void)scheduler_.OfferControl(net::MessageType::Pong, m.payload, now);
                    else { why = p.error().Describe(); reason = net::DisconnectReason::ProtocolError; end = true; }
                    break;
                case net::MessageType::Pong:
                    if (auto p = net::DecodePing(m.payload)) {
                        const std::int64_t rtt = now - p->sendUs;
                        if (rtt > 0) {
                            rttUs_ = rtt;
                            std::lock_guard lock(mutex_);
                            rttJitter_.AddRttUs(rtt);
                        }
                    }
                    break;
                case net::MessageType::KeyframeRequest:
                    ++keyframeRequests_;
                    scheduler_.MarkVideoBroken(false);  // client cannot use P-frames until next keyframe
                    if (callbacks_.onKeyframeRequested) callbacks_.onKeyframeRequested();
                    break;
                case net::MessageType::ClientStats:
                    if (auto s = net::DecodeClientStats(m.payload)) {
                        if (s->receivedFpsX100 > 0) videoWatch.OnProgress(now);  // video reaches the client
                        std::lock_guard lock(mutex_);
                        clientStats_ = *s;
                    }
                    break;
                case net::MessageType::InputEvent:
                    if (callbacks_.onInputEvent) {
                        if (auto ev = net::DecodeInputEvent(m.payload)) callbacks_.onInputEvent(*ev);
                        else { why = ev.error().Describe(); reason = net::DisconnectReason::ProtocolError; end = true; }
                    } else {
                        if (++rejectedInput_ == 1 || rejectedInput_ % 100 == 0) {
                            ORBIT_LOG_WARN("server", "rejected remote input event(s) from '{}': remote input is not authorised (total={})",
                                           outcome->clientName, rejectedInput_.load());
                        }
                    }
                    break;
                case net::MessageType::LaunchGameRequest:
                    if (hostMode_ != HostMode::GameOnly) {
                        ORBIT_LOG_WARN("server", "ignored LaunchGameRequest in desktop diagnostic mode");
                    } else if (auto req = net::DecodeLaunchGameRequest(m.payload)) {
                        if (callbacks_.onLaunchGame) callbacks_.onLaunchGame(req->gameId);
                    } else {
                        why = req.error().Describe();
                        reason = net::DisconnectReason::ProtocolError;
                        end = true;
                    }
                    break;
                case net::MessageType::StopGameRequest: {
                    const auto mode = net::DecodeU8(m.payload, net::kStopGameAndDisconnect);
                    if (mode && *mode == net::kStopGameAndDisconnect) {
                        if (hostMode_ != HostMode::GameOnly) {
                            ORBIT_LOG_WARN("server", "ignored CloseGameAndDisconnect in desktop diagnostic mode");
                        } else if (callbacks_.onCloseGameAndDisconnect) {
                            callbacks_.onCloseGameAndDisconnect();
                        }
                    } else if (callbacks_.onStopGame) {
                        callbacks_.onStopGame();
                    }
                    break;
                }
                case net::MessageType::ClientPreferences:
                    if (auto cp = net::DecodeClientPreferences(m.payload)) {
                        ORBIT_LOG_INFO("server", "client limits: {}x{} @ {} fps, {} kbps, decode={}", cp->maxWidth, cp->maxHeight,
                                       cp->maxFps, cp->maxBitrateKbps, cp->softwareDecode ? "software" : "hardware");
                        if (callbacks_.onClientPreferences) callbacks_.onClientPreferences(*cp);
                        const bool wantsUdp = (cp->flags & net::kPrefFlagUdpMedia) != 0;
                        clientWantsUdp_ = wantsUdp;
                        if (!wantsUdp) nextReprobeUs_ = 0;  // R7.0: no re-probe once the user turned UDP off
                        clientUdpV2_ = (cp->flags & net::kPrefFlagUdpV2) != 0;
                        if ((cp->flags & net::kPrefFlagCodecCaps) != 0 && !codecCapsSent_) {
                            // R7.0: only flagged (R7.0) clients ever see the CodecCaps message type.
                            codecCapsSent_ = true;
                            (void)channel.Send(net::MessageType::CodecCaps, net::Encode(net::CodecCapsMsg{hostEncodeMask_.load(), 0}));
                            ORBIT_LOG_INFO("server", "codec negotiation: host NVENC encodes {}", CodecMaskText(hostEncodeMask_.load()));
                        }
                        {
                            const bool gp = (cp->flags & net::kPrefFlagGamepad) != 0;
                            if (clientGamepad_.exchange(gp) != gp && callbacks_.onClientGamepadSupport) callbacks_.onClientGamepadSupport(gp);
                        }
                        if (wantsUdp && !Udp()) {
                            OfferUdp();
                        } else if (!wantsUdp && Udp()) {
                            StopUdp(net::UdpTransportState::TcpOnly, net::UdpFallbackReason::DisabledByUser, false);
                        }
                    }
                    break;
                case net::MessageType::CodecCaps:
                    if (auto cc = net::DecodeCodecCaps(m.payload); cc && codecCapsSent_) {
                        ORBIT_LOG_INFO("server", "codec negotiation: client hardware-decodes {}, preference {}", CodecMaskText(cc->mask),
                                       cc->preference);
                        if (callbacks_.onClientCodecCaps) callbacks_.onClientCodecCaps(*cc);
                    }
                    break;
                case net::MessageType::UdpStatus:
                    if (auto us = net::DecodeUdpStatus(m.payload)) {
                        auto u = Udp();
                        if (us->code == net::UdpStatusCode::Active && u && u->PeerValidated()) {
                            // R5.4: restart the H.264 chain on UDP with an IDR, so no P-frame continues the TCP
                            // chain across the switch (frames in flight on TCP may still arrive meanwhile).
                            scheduler_.MarkVideoBroken(false);
                            if (callbacks_.onKeyframeRequested) callbacks_.onKeyframeRequested();
                            u->SetPeerV2(clientUdpV2_.load());  // FEC parity + NACK service only for R5.4 clients
                            u->SetFecEnabled(config_.udpFec);
                            u->SetNackEnabled(config_.udpNack);
                            udpVideoSentMark = u->Stats().videoFramesSent;
                            videoWatch.Arm(now);
                            udpActive_ = true;
                            transport_ = net::UdpTransportState::UdpActive;
                            const auto st = u->Stats();
                            probeDeadlineUs_ = 0;
                            if (reprobing_.exchange(false)) {
                                ++udpRecoveries_;
                                reprobeAttempt_ = 0;
                                ORBIT_LOG_INFO("server", "media transport: UDP-GCM recovered by re-probe #{} (recoveries={}, fallbacks={}); fresh IDR on UDP",
                                               udpReprobes_.load(), udpRecoveries_.load(), udpFallbacks_.load());
                            }
                            ORBIT_LOG_INFO("server", "media transport: UDP-GCM active (control stays on TLS; client v2={}, rcvbuf={} sndbuf={})",
                                           clientUdpV2_.load(), st.rcvBufBytes, st.sndBufBytes);
                        } else if (us->code == net::UdpStatusCode::Fallback) {
                            ORBIT_LOG_INFO("server", "client reported UDP fallback ({})", net::ToString(us->reason));
                            StopUdp(net::UdpTransportState::TcpFallback, us->reason, false);
                        }
                    } else {
                        why = us.error().Describe();
                        reason = net::DisconnectReason::ProtocolError;
                        end = true;
                    }
                    break;
                case net::MessageType::GamepadState:
                    // R6.0: validated here (size, version, slot, flags); the coordinator applies the input gates.
                    // A bad payload is dropped and counted, never injected (the session stays up).
                    if (auto gp = net::DecodeGamepadStateAny(m.payload)) {
                        if (callbacks_.onGamepadState) callbacks_.onGamepadState(*gp);
                    } else {
                        if (callbacks_.onGamepadMalformed) callbacks_.onGamepadMalformed();
                        const auto n = ++malformedGamepad_;
                        if (n == 1 || n % 100 == 0) {
                            ORBIT_LOG_WARN("server", "dropped malformed GamepadState from '{}': {} (total={})", outcome->clientName,
                                           gp.error().Describe(), n);
                        }
                    }
                    break;
                case net::MessageType::Disconnect:
                    why = "client closed the session";
                    end = true;
                    break;
                default:
                    why = std::format("unexpected message type {} after handshake", static_cast<int>(m.header.type));
                    reason = net::DisconnectReason::ProtocolError;
                    end = true;
                    break;
            }
            if (end) break;
        }
        if (kickRequested_.exchange(false)) {
            why = "session terminated by the local user";
            reason = net::DisconnectReason::KickedByHost;
            break;
        }
        if (now - lastRx > 12'000'000) {
            why = "inactivity-timeout (no data from client for 12 s)";
            reason = net::DisconnectReason::Timeout;
            break;
        }
        if (udpActive_) {
            auto u = Udp();
            const auto lastRxUdp = u ? u->Stats().lastRxUs : 0;
            if (lastRxUdp > lastRx) lastRx = lastRxUdp;
            if (u) {
                const auto sentNow = u->Stats().videoFramesSent;
                if (sentNow > udpVideoSentMark) videoWatch.OnExpected(now, sentNow - udpVideoSentMark);
                udpVideoSentMark = sentNow;
            }
            if (!u || udpSendFailed_.exchange(false)) {
                StopUdp(net::UdpTransportState::TcpFallback, net::UdpFallbackReason::SocketError, true);
            } else if (now - lastRxUdp > net::kHostUdpSilenceUs) {  // R7.0: 3 -> 5.5 s, short Tailscale/ISP blips stay on UDP
                StopUdp(net::UdpTransportState::TcpFallback, net::UdpFallbackReason::HostRxTimeout, true);
            } else if (videoWatch.Stalled(now)) {
                // R5.4: ping/audio still flow over UDP but the client has reported 0 received fps for the whole
                // window while we kept sending video (R5.3 never fell back here: video froze at 0 fps).
                ORBIT_LOG_WARN("server", "UDP video stalled: {} frames sent, client reported no received video for {} ms",
                               videoWatch.ExpectedSinceProgress(), videoWatch.MsSinceProgress(now));
                StopUdp(net::UdpTransportState::TcpFallback, net::UdpFallbackReason::VideoStalled, true);
            }
        }
        // R7.0 self-healing UDP: a re-probe that got no answer gives up (media never left TCP-TLS), and the
        // next one starts on schedule while the client still prefers UDP.
        if (reprobing_.load() && transport_.load() == net::UdpTransportState::Probing && probeDeadlineUs_.load() != 0 &&
            now >= probeDeadlineUs_.load()) {
            StopUdp(net::UdpTransportState::TcpFallback, net::UdpFallbackReason::ProbeTimeout, true);
        }
        if (const auto at = nextReprobeUs_.load(); at != 0 && now >= at && transport_.load() == net::UdpTransportState::TcpFallback &&
                                                  clientWantsUdp_.load() && !Udp()) {
            nextReprobeUs_ = 0;
            OfferUdp();
        }
        if (now >= nextPing) {
            const auto ping = net::Encode(net::PingMsg{pingId++, now});
            auto u = udpActive_ ? Udp() : nullptr;
            if (!u || !u->SendPing(ping)) (void)scheduler_.OfferControl(net::MessageType::Ping, ping, now);
            nextPing = now + 1'000'000;
        }
    }
    if (stop.stop_requested()) {
        reason = net::DisconnectReason::HostStopped;
        why = "host stopped or session terminated by the host user";
    }
    // R5.4.4 teardown order: signal the sender, stop + join the UDP workers (pacer / receiver) before the
    // TLS channel goes away, tell the client, unblock the sender's socket, join it. Each step is timed so a
    // field stall is named in host.log.
    const std::int64_t td0 = NowUs();
    sender.request_stop();
    scheduler_.Close();
    StopUdp(net::UdpTransportState::TcpOnly, net::UdpFallbackReason::None, false);
    const std::int64_t tdUdp = NowUs();
    (void)channel.Send(net::MessageType::Disconnect, net::EncodeU8(static_cast<std::uint8_t>(reason)));
    channel.Shutdown();
    sender.join();
    const std::int64_t tdEnd = NowUs();
    if (tdEnd - td0 > 1'000'000) {
        ORBIT_LOG_WARN("server", "slow session teardown: udp stop {:.1f} ms, disconnect + sender join {:.1f} ms",
                       (tdUdp - td0) / 1000.0, (tdEnd - tdUdp) / 1000.0);
    }
    {
        std::lock_guard lock(mutex_);
        if (!sendFailReason_.empty() && why.find("shut down locally") != std::string::npos) {
            why = sendFailReason_;
        }
        activeChannel_ = nullptr;
    }
    scheduler_.ClearAll();
    state_ = SessionState::Listening;
    ORBIT_LOG_INFO("server", "session ended: reason={} detail={}", static_cast<int>(reason), why);
    if (callbacks_.onStreamingStopped) callbacks_.onStreamingStopped();
}

void StreamServer::SendLoop(std::stop_token stop, net::MessageChannel& channel) {
    platform::SetCurrentThreadName(L"orbit-send");
    while (!stop.stop_requested()) {
        net::VideoQueuePopResult staleOnlyMeta;
        auto item = scheduler_.PopNext(stop, 100ms, &NowUs, staleOnlyMeta);
        if (staleOnlyMeta.requestKeyframe && callbacks_.onKeyframeRequested) callbacks_.onKeyframeRequested();
        if (!item) continue;

        if (item->priority == net::SendPriority::Control && item->control) {
            auto st = channel.Send(item->control->type, item->control->payload);
            if (!st) {
                const std::string detail = std::format("control-send-failed code={} native={} detail={}",
                                                       static_cast<int>(st.error().code), st.error().native,
                                                       st.error().Describe());
                ORBIT_LOG_WARN("server", "{}", detail);
                {
                    std::lock_guard lock(mutex_);
                    if (sendFailReason_.empty()) sendFailReason_ = detail;
                }
                channel.Shutdown();
                return;
            }
            continue;
        }
        if (item->priority == net::SendPriority::Audio && item->audio) {
            net::AudioFrameHeaderMsg h{item->audio->sequence, item->audio->timestampUs};
            const auto hdr = net::Encode(h);
            // An (unusual) Opus packet above the UDP budget simply goes over TCP; it is not a UDP failure.
            if (udpActive_ && hdr.size() + item->audio->data.size() <= net::udp::kMaxPlaintext) {
                if (auto u = Udp(); u && u->SendAudio(hdr, item->audio->data)) continue;
                udpSendFailed_ = true;  // the session loop falls back; this packet goes over TCP below
            }
            auto st = channel.Send(net::MessageType::AudioFrame, hdr, item->audio->data);
            if (!st) {
                const std::string detail = std::format("audio-send-failed code={} native={} detail={}",
                                                       static_cast<int>(st.error().code), st.error().native,
                                                       st.error().Describe());
                ORBIT_LOG_WARN("server", "{}", detail);
                {
                    std::lock_guard lock(mutex_);
                    if (sendFailReason_.empty()) sendFailReason_ = detail;
                }
                channel.Shutdown();
                return;
            }
            continue;
        }
        if (item->priority == net::SendPriority::Video && item->video) {
            if (item->videoMeta.requestKeyframe && callbacks_.onKeyframeRequested) callbacks_.onKeyframeRequested();
            queueWaitMs_.AddUs(item->videoMeta.queueWaitUs);
            auto& frame = item->video->payload;
            net::VideoFrameHeaderMsg h;
            h.frameNumber = frame->frameNumber;
            h.captureUs = frame->captureUs;
            h.sendUs = NowUs();
            h.keyframe = frame->keyframe;
            const auto header = net::Encode(h);
            StopWatch sendTimer;
            Status st = Ok();
            bool sentUdp = false;
            if (udpActive_) {
                if (auto u = Udp(); u && u->SendVideo(header, frame->data, frame->keyframe)) sentUdp = true;
                else udpSendFailed_ = true;
            }
            if (!sentUdp) st = channel.Send(net::MessageType::VideoFrame, header, frame->data);
            const auto sendElapsedUs = sendTimer.ElapsedUs();
            lastSendUs_.store(sendElapsedUs, std::memory_order_relaxed);
            if (sendElapsedUs > 5000) {
                ++slowSendCount_;
                ORBIT_LOG_DEBUG("server", "slow send: {} bytes took {:.1f} ms", frame->data.size(), sendElapsedUs / 1000.0);
            }
            if (!st) {
                const std::string detail = std::format("video-send-failed code={} native={} detail={}",
                                                       static_cast<int>(st.error().code), st.error().native,
                                                       st.error().Describe());
                ORBIT_LOG_WARN("server", "{}", detail);
                {
                    std::lock_guard lock(mutex_);
                    if (sendFailReason_.empty()) sendFailReason_ = detail;
                }
                channel.Shutdown();
                return;
            }
            ++framesSent_;
            sentRate_.Add();
            sentBytes_.Add(frame->data.size());
        }
    }
}

void StreamServer::OfferFrame(encoder::EncodedFrame&& frame) {
    if (state_.load() != SessionState::Streaming) return;
    const bool key = frame.keyframe;
    const auto res = scheduler_.OfferVideo(std::make_shared<encoder::EncodedFrame>(std::move(frame)), key, NowUs());
    if (res.requestKeyframe && callbacks_.onKeyframeRequested) callbacks_.onKeyframeRequested();
}

void StreamServer::OfferAudioFrame(OutboundAudioFrame&& audio) {
    if (state_.load() != SessionState::Streaming) return;
    (void)scheduler_.OfferAudio(std::move(audio));
}

void StreamServer::SendGameCatalog(const net::GameCatalogMsg& catalog) {
    if (state_.load() == SessionState::Streaming) {
        (void)scheduler_.OfferControl(net::MessageType::GameCatalog, net::Encode(catalog), NowUs());
    }
}

void StreamServer::SendSessionStatus(const net::SessionStatusMsg& status) {
    if (state_.load() == SessionState::Streaming) {
        (void)scheduler_.OfferControl(net::MessageType::SessionStatus, net::Encode(status), NowUs());
    }
}

void StreamServer::SendAudioConfig(const net::AudioConfigMsg& cfg) {
    if (state_.load() == SessionState::Streaming) {
        (void)scheduler_.OfferControl(net::MessageType::AudioConfig, net::Encode(cfg), NowUs());
    }
}

void StreamServer::SendInputStatus(const net::InputStatusMsg& status) {
    if (state_.load() == SessionState::Streaming) {
        (void)scheduler_.OfferControl(net::MessageType::InputStatus, net::Encode(status), NowUs());
    }
}

void StreamServer::SendInputDiagnostics(const net::InputDiagnosticsMsg& diag) {
    if (state_.load() == SessionState::Streaming) {
        (void)scheduler_.OfferControl(net::MessageType::InputDiagnostics, net::Encode(diag), NowUs());
    }
}

void StreamServer::ResetVideoGate() {
    scheduler_.MarkVideoBroken(true);
}

void StreamServer::DisconnectClient() {
    // The session loop sends Disconnect(KickedByHost) and closes within ~200 ms.
    if (state_.load() == SessionState::Streaming) kickRequested_ = true;
}

ServerStatsSnapshot StreamServer::Stats() {
    ServerStatsSnapshot s;
    s.state = state_.load();
    {
        std::lock_guard lock(mutex_);
        s.clientName = clientName_;
        s.peer = peer_;
        s.tlsProtocolVersion = tlsProtocolVersion_;
        s.client = clientStats_;
        s.networkJitterMs = rttJitter_.JitterMs();
    }
    const auto qStats = scheduler_.VideoStats(NowUs());
    s.sentFps = sentRate_.PerSecond();
    s.sentKbps = sentBytes_.PerSecond() * 8.0 / 1000.0;
    s.queueDepth = qStats.depth;
    s.framesSent = framesSent_;
    s.framesDroppedQueueFull = qStats.droppedQueueFull;
    s.framesDroppedStale = qStats.droppedStale;
    s.framesDiscardedAwaitingKeyframe = qStats.discardedAwaitKey;
    s.keyframeRequests = keyframeRequests_;
    s.rejectedInputEvents = rejectedInput_;
    s.rttMs = rttUs_.load() / 1000.0;
    s.lastSendMs = lastSendUs_.load(std::memory_order_relaxed) / 1000.0;
    s.avgQueueWaitMs = queueWaitMs_.Get().avgMs;
    s.oldestQueuedFrameAgeMs = qStats.oldestAgeMs;
    s.slowSendCount = slowSendCount_.load(std::memory_order_relaxed);
    s.authFailures = guard_.Failures();
    s.transport = transport_.load();
    s.lastFallbackReason = lastFallback_.load();
    s.udpFallbacks = udpFallbacks_.load();
    s.udpRecoveries = udpRecoveries_.load();
    s.udpReprobes = udpReprobes_.load();
    if (auto u = const_cast<StreamServer*>(this)->Udp()) s.udp = u->Stats();
    s.directP2p = directP2p_.load();
    s.udpPayloadBudget = udpPayloadBudget_.load();
    s.natType = directMedia_.natType;
    return s;
}

}  // namespace orbit::host

namespace orbit::host {

void StreamServer::RotatePairingCode(security::SessionCode code) {
    std::lock_guard lock(codeMutex_);
    code_ = std::move(code);
    codeIssuedUs_ = NowUs();
    ORBIT_LOG_INFO("server", "new pairing code issued (valid {} min)", config_.pairingCodeMinutes);
}

std::int64_t StreamServer::PairingCodeSecondsLeft() const {
    if (config_.pairingCodeMinutes == 0) return -1;
    std::lock_guard lock(codeMutex_);
    const std::int64_t left =
        static_cast<std::int64_t>(config_.pairingCodeMinutes) * 60 - (NowUs() - codeIssuedUs_) / 1'000'000;
    return left > 0 ? left : 0;
}

}  // namespace orbit::host

namespace orbit::host {

void StreamServer::NoteConnection(const std::string& peer, std::string result, bool ok, bool counted) {
    std::lock_guard lock(reportMutex_);
    if (counted) {
        if (ok) ++report_.succeeded;
        else ++report_.failed;
    }
    report_.lastPeer = peer;
    report_.lastResult = std::move(result);
    report_.lastOk = ok;
    report_.lastUnix = security::UnixNow();
}

ConnectionReport StreamServer::Connections() const {
    std::lock_guard lock(reportMutex_);
    return report_;
}

}  // namespace orbit::host

namespace orbit::host {

std::shared_ptr<net::udp::UdpMediaServer> StreamServer::Udp() {
    std::lock_guard lock(udpMutex_);
    return udp_;
}

void StreamServer::OfferUdp() {
    // Never over plaintext (the key would be readable) and only when the Host owner allows it.
    if (!sessionTls_.load() || !config_.udpMedia) return;
    net::udp::UdpMediaServer::Callbacks cb;
    cb.onPong = [this](std::span<const std::uint8_t> payload) {
        if (auto p = net::DecodePing(payload)) {
            const std::int64_t rtt = NowUs() - p->sendUs;
            if (rtt > 0) {
                rttUs_ = rtt;
                std::lock_guard lock(mutex_);
                rttJitter_.AddRttUs(rtt);
            }
        }
    };
    auto u = net::udp::UdpMediaServer::Create(config_.bindAddress, std::move(cb), directMedia_.socketFactory ? directMedia_.socketFactory() : nullptr);
    if (!u) {
        ORBIT_LOG_WARN("server", "UDP media unavailable, staying on TCP-TLS: {}", u.error().Describe());
        transport_ = net::UdpTransportState::TcpFallback;
        lastFallback_ = net::UdpFallbackReason::SocketError;
        reprobing_ = false;
        ScheduleReprobe();
        return;
    }
    std::shared_ptr<net::udp::UdpMediaServer> shared(std::move(*u));
    shared->SetPayloadBudget(udpPayloadBudget_.load());
    {
        std::lock_guard lock(udpMutex_);
        udp_ = shared;
    }
    // R7.0: an offer made while media runs on TCP-TLS after a fallback is a re-probe (fresh key, fresh port).
    const bool reprobe = transport_.load() == net::UdpTransportState::TcpFallback;
    reprobing_ = reprobe;
    if (reprobe) {
        ++udpReprobes_;
        ORBIT_LOG_INFO("server", "UDP re-probe #{}: media stays on TCP-TLS until the authenticated UDP probe succeeds", udpReprobes_.load());
    }
    probeDeadlineUs_ = NowUs() + net::kReprobeAnswerTimeoutUs;
    transport_ = net::UdpTransportState::Probing;
    ApplyPacing();
    auto offerMsg = shared->Offer();
    offerMsg.flags |= net::kUdpOfferFlagV2;  // R5.4 extensions (R5.3 clients ignore the bit)
    auto offer = net::Encode(offerMsg);
    security::SecureZero(offerMsg.key.data(), offerMsg.key.size());
    (void)scheduler_.OfferControl(net::MessageType::UdpOffer, offer, NowUs());
    security::SecureZero(offer.data(), offer.size());
    ORBIT_LOG_INFO("server", "offered encrypted UDP media on port {} (AES-256-GCM, key sent over TLS only)", shared->Offer().port);
}

void StreamServer::ScheduleReprobe() {
    if (!clientWantsUdp_.load() || !config_.udpMedia || !sessionTls_.load() || state_.load() != SessionState::Streaming) {
        nextReprobeUs_ = 0;
        return;
    }
    const int attempt = reprobeAttempt_++;
    const std::int64_t initial = std::max<std::int64_t>(config_.udpReprobeInitialMs, 100);
    const std::int64_t capMs = std::max<std::int64_t>(config_.udpReprobeMaxMs, initial);
    const std::int64_t delayMs = std::min<std::int64_t>(initial * (std::min(attempt, 16) + 1), capMs);
    nextReprobeUs_ = NowUs() + delayMs * 1000;
    ORBIT_LOG_INFO("server", "UDP re-probe scheduled in {} ms (attempt {})", delayMs, attempt + 1);
}

void StreamServer::StopUdp(net::UdpTransportState next, net::UdpFallbackReason reason, bool notifyClient) {
    std::shared_ptr<net::udp::UdpMediaServer> old;
    {
        std::lock_guard lock(udpMutex_);
        old.swap(udp_);
    }
    const bool wasActive = udpActive_.exchange(false);
    udpSendFailed_ = false;
    const bool failedReprobe = reprobing_.exchange(false) && !wasActive;
    probeDeadlineUs_ = 0;
    if (next == net::UdpTransportState::TcpFallback) {
        if (old || nextReprobeUs_.load() == 0) ScheduleReprobe();  // R7.0: media keeps flowing on TCP-TLS; UDP is tried again later
    } else {
        nextReprobeUs_ = 0;
        reprobeAttempt_ = 0;
    }
    if (!old) return;
    if (next == net::UdpTransportState::TcpFallback && failedReprobe) {
        ORBIT_LOG_INFO("server", "UDP re-probe #{} failed ({}); media stays on TCP-TLS", udpReprobes_.load(), net::ToString(reason));
    } else if (next == net::UdpTransportState::TcpFallback) {
        ++udpFallbacks_;
        lastFallback_ = reason;
        const auto us = old->Stats();
        ORBIT_LOG_WARN("server",
                       "media transport: falling back to TCP-TLS ({}); udp sent {} datagrams / {} video frames ({} paced, max spread {} us), send errors {}",
                       net::ToString(reason), us.datagramsSent, us.videoFramesSent, us.pacedFrames, us.maxPaceSpreadUs, us.sendErrors);
    }
    if (notifyClient) {
        (void)scheduler_.OfferControl(net::MessageType::UdpStatus,
                                      net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Fallback,
                                                                    net::ForPeer(reason, clientUdpV2_.load(), net::UdpFallbackReason::HostRxTimeout)}),
                                      NowUs());
    }
    if (wasActive && state_.load() == SessionState::Streaming) {
        // Frames in flight on UDP may be lost: restart the H.264 chain on TCP with an IDR.
        scheduler_.MarkVideoBroken(false);
        if (callbacks_.onKeyframeRequested) callbacks_.onKeyframeRequested();
    }
    old->Stop();
    transport_ = next;  // published last: observers see the fallback only once the IDR was requested
}

}  // namespace orbit::host

namespace orbit::host {

void StreamServer::SendGamepadRumble(const net::GamepadRumbleMsg& rumble) {
    if (state_.load() == SessionState::Streaming && clientGamepad_.load()) {
        (void)scheduler_.OfferControl(net::MessageType::GamepadRumble, net::Encode(rumble), NowUs());
    }
}

void StreamServer::SendGamepadHostStatus(const net::GamepadHostStatusMsg& status) {
    if (state_.load() == SessionState::Streaming && clientGamepad_.load()) {
        (void)scheduler_.OfferControl(net::MessageType::GamepadHostStatus, net::Encode(status), NowUs());
    }
}

}  // namespace orbit::host
