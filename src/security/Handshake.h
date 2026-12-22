#pragma once

#include "security/Crypto.h"

namespace orbit::security {

// Mutual challenge-response over a shared session code. The code itself never
// crosses the connection; each side proves knowledge of it with HMAC-SHA256
// over both fresh 32-byte nonces, with different labels per direction so a
// proof cannot be reflected back.
//
// NOTE: this authenticates, it does not encrypt. The development build only
// allows loopback connections; LAN mode requires an encrypted transport
// (see docs/SECURITY.md) and is disabled until that exists.
[[nodiscard]] Result<Bytes32> ClientProof(const SessionCode& code, const Bytes32& hostNonce, const Bytes32& clientNonce);
[[nodiscard]] Result<Bytes32> HostProof(const SessionCode& code, const Bytes32& hostNonce, const Bytes32& clientNonce);

// Same scheme keyed by a paired device's 256-bit secret (protocol v2), bound to its device id.
[[nodiscard]] Result<Bytes32> DeviceClientProof(std::span<const std::uint8_t> secret, std::span<const std::uint8_t> deviceId,
                                                const Bytes32& hostNonce, const Bytes32& clientNonce);
[[nodiscard]] Result<Bytes32> DeviceHostProof(std::span<const std::uint8_t> secret, std::span<const std::uint8_t> deviceId,
                                              const Bytes32& hostNonce, const Bytes32& clientNonce);

}  // namespace orbit::security
