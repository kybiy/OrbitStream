#pragma once

#include <functional>
#include <optional>
#include <string>

#include "core/Result.h"
#include "network/Socket.h"
#include "security/AuthGuard.h"
#include "security/Crypto.h"
#include "security/SecretStore.h"

namespace orbit::net {

struct HostHandshakeContext {
    const security::SessionCode* code = nullptr;
    security::AuthGuard* guard = nullptr;
    // Asks the local user; returns true to allow. May block (bounded by the prompt's own timeout).
    // Only asked when pairing with the session code; paired devices were approved already.
    std::function<bool(const std::string& clientName, const std::string& peer)> consent;
    StreamConfigMsg streamConfig;
    std::string peer;
    std::uint32_t stepTimeoutMs = 5000;

    // ---- protocol v2 device credentials (all optional) -------------------------------------
    // Secret of an active paired device (unknown / revoked / expired -> nullopt).
    std::function<std::optional<security::Bytes32>(const security::DeviceId&)> deviceSecret;
    // Issues a credential after a successful code pairing. Set ONLY when the transport is TLS:
    // device secrets never cross an unencrypted connection.
    std::function<Result<DeviceGrantMsg>(const std::string& clientName)> issueDevice;
    // False once the pairing code expired (code pairing refused, paired devices still work).
    std::function<bool()> codeUsable;
};

struct HandshakeOutcome {
    std::string clientName;
    std::string deviceIdHex;  // set when authenticated with (or newly issued) a device credential
    bool pairedWithCode = false;
    bool newDeviceIssued = false;
};

// Host side: Hello -> Challenge -> AuthResponse -> (consent) -> AuthResult [+ DeviceGrant] + StreamConfig.
// On any failure the appropriate AuthResult is sent (when possible) and an error returned.
[[nodiscard]] Result<HandshakeOutcome> RunHostHandshake(MessageChannel& channel, const HostHandshakeContext& ctx);

struct ClientCredential {
    security::DeviceId deviceId{};
    security::Bytes32 secret{};
};

struct ClientHandshakeResult {
    StreamConfigMsg config;
    std::optional<DeviceGrantMsg> grant;  // new credential to store (DPAPI) for this host
    bool usedDeviceCredential = false;
};

// Client side (mutual authentication). Uses the device credential when given, otherwise the code.
// ErrorCode::NotFound means "this device is no longer paired": drop the credential.
[[nodiscard]] Result<ClientHandshakeResult> RunClientHandshakeV2(MessageChannel& channel, const security::SessionCode* code,
                                                                 const ClientCredential* credential,
                                                                 const std::string& clientName,
                                                                 std::uint32_t stepTimeoutMs, std::uint32_t consentTimeoutMs);

// Code-only convenience wrapper (tests, tools).
[[nodiscard]] Result<StreamConfigMsg> RunClientHandshake(MessageChannel& channel, const security::SessionCode& code,
                                                         const std::string& clientName, std::uint32_t stepTimeoutMs,
                                                         std::uint32_t consentTimeoutMs);

}  // namespace orbit::net
