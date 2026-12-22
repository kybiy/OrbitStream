#include "network/Handshake.h"

#include <format>

#include "core/Clock.h"
#include "core/Log.h"
#include "security/Handshake.h"

namespace orbit::net {
namespace {

std::string_view MessageTypeName(MessageType type) noexcept {
    switch (type) {
        case MessageType::Hello: return "Hello";
        case MessageType::Challenge: return "Challenge";
        case MessageType::AuthResponse: return "AuthResponse";
        case MessageType::AuthResult: return "AuthResult";
        case MessageType::StreamConfig: return "StreamConfig";
        case MessageType::VideoFrame: return "VideoFrame";
        case MessageType::KeyframeRequest: return "KeyframeRequest";
        case MessageType::Ping: return "Ping";
        case MessageType::Pong: return "Pong";
        case MessageType::ClientStats: return "ClientStats";
        case MessageType::Disconnect: return "Disconnect";
        case MessageType::InputEvent: return "InputEvent";
        case MessageType::GameCatalog: return "GameCatalog";
        case MessageType::LaunchGameRequest: return "LaunchGameRequest";
        case MessageType::StopGameRequest: return "StopGameRequest";
        case MessageType::SessionStatus: return "SessionStatus";
        case MessageType::AudioConfig: return "AudioConfig";
        case MessageType::AudioFrame: return "AudioFrame";
        case MessageType::InputStatus: return "InputStatus";
        case MessageType::GamepadState: return "GamepadState";
        case MessageType::DeviceGrant: return "DeviceGrant";
        case MessageType::ClientPreferences: return "ClientPreferences";
        case MessageType::InputDiagnostics: return "InputDiagnostics";
        case MessageType::UdpOffer: return "UdpOffer";
        case MessageType::UdpStatus: return "UdpStatus";
        case MessageType::GamepadRumble: return "GamepadRumble";
        case MessageType::GamepadHostStatus: return "GamepadHostStatus";
    }
    return "Unknown";
}

Result<Message> Expect(MessageChannel& ch, MessageType type, std::uint32_t timeoutMs) {
    auto m = ch.Receive(timeoutMs);
    if (!m) return std::unexpected(m.error());
    if (!*m) {
        return MakeError(ErrorCode::Timeout,
                         std::format("handshake step timed out waiting for {} ({} ms)", MessageTypeName(type), timeoutMs));
    }
    if ((*m)->header.type == MessageType::Disconnect) {
        return MakeError(ErrorCode::Closed,
                         std::format("peer disconnected while waiting for {}", MessageTypeName(type)));
    }
    if ((*m)->header.type != type) {
        return MakeError(ErrorCode::ProtocolError,
                         std::format("unexpected message type {} ({}) while expecting {} ({})",
                                     MessageTypeName((*m)->header.type), static_cast<int>((*m)->header.type),
                                     MessageTypeName(type), static_cast<int>(type)));
    }
    return std::move(**m);
}

void SendResult(MessageChannel& ch, AuthStatus status, const std::array<std::uint8_t, 32>& proof = {}) {
    AuthResultMsg r;
    r.status = status;
    r.hostProof = proof;
    (void)ch.Send(MessageType::AuthResult, Encode(r));
}

}  // namespace

Result<HandshakeOutcome> RunHostHandshake(MessageChannel& ch, const HostHandshakeContext& ctx) {
    ORBIT_LOG_DEBUG("handshake", "host awaiting Hello from {} (timeout={} ms)", ctx.peer, ctx.stepTimeoutMs);
    auto helloMsg = Expect(ch, MessageType::Hello, ctx.stepTimeoutMs);
    if (!helloMsg) return std::unexpected(helloMsg.error());
    auto hello = DecodeHello(helloMsg->payload);
    if (!hello) return std::unexpected(hello.error());
    ORBIT_LOG_DEBUG("handshake", "host received Hello from '{}' ({}) protocol=v{}", hello->clientName, ctx.peer,
                    hello->protocolVersion);
    if (hello->protocolVersion != kProtocolVersion) {
        ORBIT_LOG_WARN("handshake", "protocol version mismatch from {} (got v{}, expected v{})", ctx.peer,
                       hello->protocolVersion, kProtocolVersion);
        SendResult(ch, AuthStatus::VersionMismatch);
        return MakeError(ErrorCode::ProtocolError, "client protocol version mismatch");
    }
    if (!ctx.guard->MayAttempt(NowUs())) {
        ORBIT_LOG_WARN("handshake", "auth locked out for {} (consecutive failures={})", ctx.peer, ctx.guard->Failures());
        SendResult(ch, AuthStatus::LockedOut);
        return MakeError(ErrorCode::PermissionDenied, "too many failed attempts: authentication temporarily locked");
    }

    // Which secret authenticates this connection: a paired device's, or the pairing code.
    const bool wantsDevice = !security::IsZero(hello->deviceId);
    std::optional<security::Bytes32> deviceSecret;
    if (wantsDevice) {
        if (ctx.deviceSecret) deviceSecret = ctx.deviceSecret(hello->deviceId);
        if (!deviceSecret) {
            ORBIT_LOG_WARN("handshake", "'{}' ({}) presented an unknown, revoked or expired device credential", hello->clientName,
                           ctx.peer);
            ctx.guard->RecordFailure(NowUs());
            SendResult(ch, AuthStatus::DeviceNotPaired);
            return MakeError(ErrorCode::AuthFailed, "device credential unknown, revoked or expired");
        }
    } else if (ctx.codeUsable && !ctx.codeUsable()) {
        ORBIT_LOG_WARN("handshake", "'{}' ({}) tried to pair with an expired pairing code", hello->clientName, ctx.peer);
        SendResult(ch, AuthStatus::PairingCodeExpired);
        return MakeError(ErrorCode::AuthFailed, "pairing code expired");
    }
    const std::string deviceHex = wantsDevice ? security::HexLower(hello->deviceId) : std::string{};

    ChallengeMsg challenge;
    ORBIT_TRY(security::RandomBytes(challenge.hostNonce));
    ORBIT_TRY(ch.Send(MessageType::Challenge, Encode(challenge)));
    ORBIT_LOG_DEBUG("handshake", "host sent Challenge to {} (awaiting AuthResponse, timeout={} ms)", ctx.peer,
                    ctx.stepTimeoutMs);

    auto respMsg = Expect(ch, MessageType::AuthResponse, ctx.stepTimeoutMs);
    if (!respMsg) {
        ctx.guard->RecordFailure(NowUs());
        return std::unexpected(respMsg.error());
    }
    auto resp = DecodeAuthResponse(respMsg->payload);
    if (!resp) {
        ctx.guard->RecordFailure(NowUs());
        return std::unexpected(resp.error());
    }
    auto expected = deviceSecret
                        ? security::DeviceClientProof(*deviceSecret, hello->deviceId, challenge.hostNonce, hello->clientNonce)
                        : security::ClientProof(*ctx.code, challenge.hostNonce, hello->clientNonce);
    if (!expected) return std::unexpected(expected.error());
    if (!security::ConstantTimeEqual(*expected, resp->proof)) {
        ctx.guard->RecordFailure(NowUs());
        SendResult(ch, AuthStatus::Denied);
        return MakeError(ErrorCode::AuthFailed,
                         std::format("wrong {} from '{}' ({} consecutive failure(s))",
                                     deviceSecret ? "device credential" : "session code", hello->clientName,
                                     ctx.guard->Failures()));
    }

    if (ctx.consent && !deviceSecret) {
        ORBIT_LOG_INFO("handshake", "session code verified for '{}' ({}); awaiting local consent", hello->clientName,
                       ctx.peer);
        if (!ctx.consent(hello->clientName, ctx.peer)) {
            ORBIT_LOG_WARN("handshake", "local user denied consent for '{}' ({})", hello->clientName, ctx.peer);
            SendResult(ch, AuthStatus::ConsentRefused);
            return MakeError(ErrorCode::PermissionDenied, "the local user did not allow this connection");
        }
    }
    ctx.guard->RecordSuccess();

    auto hostProof = deviceSecret
                         ? security::DeviceHostProof(*deviceSecret, hello->deviceId, challenge.hostNonce, hello->clientNonce)
                         : security::HostProof(*ctx.code, challenge.hostNonce, hello->clientNonce);
    if (deviceSecret) security::SecureZero(deviceSecret->data(), deviceSecret->size());
    if (!hostProof) return std::unexpected(hostProof.error());
    AuthResultMsg ok;
    ok.status = AuthStatus::Ok;
    ok.hostProof = *hostProof;
    ORBIT_TRY(ch.Send(MessageType::AuthResult, Encode(ok)));

    HandshakeOutcome outcome{hello->clientName, deviceHex, !wantsDevice, false};
    if (!wantsDevice && ctx.issueDevice) {
        auto grant = ctx.issueDevice(hello->clientName);
        if (grant) {
            auto bytes = Encode(*grant);
            const auto st = ch.Send(MessageType::DeviceGrant, bytes);
            security::SecureZero(bytes.data(), bytes.size());
            outcome.deviceIdHex = security::HexLower(grant->deviceId);
            security::SecureZero(grant->secret.data(), grant->secret.size());
            ORBIT_TRY(st);
            outcome.newDeviceIssued = true;
        } else {
            ORBIT_LOG_WARN("handshake", "could not issue a device credential: {}", grant.error().Describe());
        }
    }
    ORBIT_TRY(ch.Send(MessageType::StreamConfig, Encode(ctx.streamConfig)));
    ORBIT_LOG_INFO("handshake", "host handshake succeeded for '{}' ({}) via {}{}", hello->clientName, ctx.peer,
                   wantsDevice ? "paired device " + deviceHex.substr(0, 8) : std::string("pairing code"),
                   outcome.newDeviceIssued ? " (device credential issued)" : "");
    return outcome;
}

Result<ClientHandshakeResult> RunClientHandshakeV2(MessageChannel& ch, const security::SessionCode* code,
                                                   const ClientCredential* cred, const std::string& clientName,
                                                   std::uint32_t stepTimeoutMs, std::uint32_t consentTimeoutMs) {
    if (!cred && !code) return MakeError(ErrorCode::InvalidArgument, "enter the pairing code shown by the host");
    HelloMsg hello;
    hello.clientName = clientName;
    if (cred) hello.deviceId = cred->deviceId;
    ORBIT_TRY(security::RandomBytes(hello.clientNonce));
    ORBIT_LOG_DEBUG("handshake", "client sending Hello as '{}' using {} (stepTimeout={} ms, consentTimeout={} ms)", clientName,
                    cred ? "device credential" : "pairing code", stepTimeoutMs, consentTimeoutMs);
    ORBIT_TRY(ch.Send(MessageType::Hello, Encode(hello)));

    auto first = ch.Receive(stepTimeoutMs);
    if (!first) return std::unexpected(first.error());
    if (!*first) {
        return MakeError(ErrorCode::Timeout, std::format("no answer from host to Hello ({} ms)", stepTimeoutMs));
    }
    if ((*first)->header.type == MessageType::AuthResult) {
        // The host answers Hello directly with AuthResult when it refuses before the challenge.
        auto early = DecodeAuthResult((*first)->payload);
        if (!early) return std::unexpected(early.error());
        switch (early->status) {
            case AuthStatus::LockedOut: return MakeError(ErrorCode::AuthFailed, "too many failed attempts; the host is temporarily locked", AuthNative(AuthStatus::LockedOut));
            case AuthStatus::Busy: return MakeError(ErrorCode::Unavailable, "the host is busy", AuthNative(AuthStatus::Busy));
            case AuthStatus::PairingCodeExpired:
                return MakeError(ErrorCode::AuthFailed, "the pairing code expired: create a new pairing code on the host", AuthNative(AuthStatus::PairingCodeExpired));
            case AuthStatus::DeviceNotPaired:
                return MakeError(ErrorCode::NotFound,
                                 "this device is no longer paired with the host (revoked or expired): pair again with a new code",
                                 AuthNative(AuthStatus::DeviceNotPaired));
            default: return MakeError(ErrorCode::ProtocolError, "the host refused the connection (protocol version mismatch?)", AuthNative(early->status));
        }
    }
    if ((*first)->header.type != MessageType::Challenge) {
        return MakeError(ErrorCode::ProtocolError,
                         std::format("unexpected message {} instead of Challenge", MessageTypeName((*first)->header.type)));
    }
    auto challenge = DecodeChallenge((*first)->payload);
    if (!challenge) return std::unexpected(challenge.error());

    AuthResponseMsg resp;
    auto proof = cred ? security::DeviceClientProof(cred->secret, cred->deviceId, challenge->hostNonce, hello.clientNonce)
                      : security::ClientProof(*code, challenge->hostNonce, hello.clientNonce);
    if (!proof) return std::unexpected(proof.error());
    resp.proof = *proof;
    ORBIT_LOG_DEBUG("handshake", "client sending AuthResponse (awaiting AuthResult up to {} ms)", consentTimeoutMs);
    ORBIT_TRY(ch.Send(MessageType::AuthResponse, Encode(resp)));

    // The host may be waiting for the local user's consent: allow longer.
    auto resultMsg = Expect(ch, MessageType::AuthResult, consentTimeoutMs);
    if (!resultMsg) return std::unexpected(resultMsg.error());
    auto result = DecodeAuthResult(resultMsg->payload);
    if (!result) return std::unexpected(result.error());
    switch (result->status) {
        case AuthStatus::Ok: break;
        case AuthStatus::Denied:
            return cred ? MakeError(ErrorCode::NotFound, "the host rejected this device's credential: pair again with a new code", AuthNative(AuthStatus::Denied))
                        : MakeError(ErrorCode::AuthFailed, "the host rejected the pairing code (check it, or create a new one)", AuthNative(AuthStatus::Denied));
        case AuthStatus::LockedOut: return MakeError(ErrorCode::AuthFailed, "too many failed attempts; the host is temporarily locked", AuthNative(AuthStatus::LockedOut));
        case AuthStatus::ConsentRefused: return MakeError(ErrorCode::PermissionDenied, "the host user declined the connection", AuthNative(AuthStatus::ConsentRefused));
        case AuthStatus::Busy: return MakeError(ErrorCode::Unavailable, "the host is already streaming to another client", AuthNative(AuthStatus::Busy));
        case AuthStatus::VersionMismatch: return MakeError(ErrorCode::ProtocolError, "protocol version mismatch: update both Host and Client", AuthNative(AuthStatus::VersionMismatch));
        case AuthStatus::PairingCodeExpired: return MakeError(ErrorCode::AuthFailed, "the pairing code expired: create a new one on the host", AuthNative(AuthStatus::PairingCodeExpired));
        case AuthStatus::DeviceNotPaired: return MakeError(ErrorCode::NotFound, "this device is no longer paired with the host", AuthNative(AuthStatus::DeviceNotPaired));
    }
    auto expectedHost = cred ? security::DeviceHostProof(cred->secret, cred->deviceId, challenge->hostNonce, hello.clientNonce)
                             : security::HostProof(*code, challenge->hostNonce, hello.clientNonce);
    if (!expectedHost) return std::unexpected(expectedHost.error());
    if (!security::ConstantTimeEqual(*expectedHost, result->hostProof)) {
        return MakeError(ErrorCode::AuthFailed, "the host could not prove it knows the shared secret (impostor?)");
    }
    ClientHandshakeResult out;
    out.usedDeviceCredential = cred != nullptr;
    auto next = ch.Receive(stepTimeoutMs);
    if (!next) return std::unexpected(next.error());
    if (!*next) return MakeError(ErrorCode::Timeout, "handshake step timed out waiting for StreamConfig");
    if ((*next)->header.type == MessageType::DeviceGrant) {
        auto grant = DecodeDeviceGrant((*next)->payload);
        security::SecureZero((*next)->payload.data(), (*next)->payload.size());
        if (!grant) return std::unexpected(grant.error());
        out.grant = *grant;
        next = ch.Receive(stepTimeoutMs);
        if (!next) return std::unexpected(next.error());
        if (!*next) return MakeError(ErrorCode::Timeout, "handshake step timed out waiting for StreamConfig");
    }
    if ((*next)->header.type != MessageType::StreamConfig) {
        return MakeError(ErrorCode::ProtocolError,
                         std::format("unexpected message {} instead of StreamConfig", MessageTypeName((*next)->header.type)));
    }
    auto cfg = DecodeStreamConfig((*next)->payload);
    if (!cfg) return std::unexpected(cfg.error());
    out.config = *cfg;
    ORBIT_LOG_DEBUG("handshake", "client received StreamConfig; handshake complete");
    return out;
}

Result<StreamConfigMsg> RunClientHandshake(MessageChannel& ch, const security::SessionCode& code,
                                           const std::string& clientName, std::uint32_t stepTimeoutMs,
                                           std::uint32_t consentTimeoutMs) {
    auto r = RunClientHandshakeV2(ch, &code, nullptr, clientName, stepTimeoutMs, consentTimeoutMs);
    if (!r) return std::unexpected(r.error());
    return r->config;
}

}  // namespace orbit::net
