#include "security/Handshake.h"

#include <string_view>
#include <vector>

namespace orbit::security {
namespace {

Result<Bytes32> Proof(const SessionCode& code, std::string_view label, const Bytes32& first, const Bytes32& second) {
    std::vector<std::uint8_t> msg(label.begin(), label.end());
    msg.insert(msg.end(), first.begin(), first.end());
    msg.insert(msg.end(), second.begin(), second.end());
    return HmacSha256(code.Key(), msg);
}

Result<Bytes32> DeviceProof(std::span<const std::uint8_t> secret, std::string_view label, const Bytes32& first,
                            const Bytes32& second, std::span<const std::uint8_t> deviceId) {
    std::vector<std::uint8_t> msg(label.begin(), label.end());
    msg.insert(msg.end(), deviceId.begin(), deviceId.end());
    msg.insert(msg.end(), first.begin(), first.end());
    msg.insert(msg.end(), second.begin(), second.end());
    return HmacSha256(secret, msg);
}

}  // namespace

Result<Bytes32> DeviceClientProof(std::span<const std::uint8_t> secret, std::span<const std::uint8_t> deviceId,
                                  const Bytes32& hostNonce, const Bytes32& clientNonce) {
    return DeviceProof(secret, "OrbitStream/v2/device-client-proof", hostNonce, clientNonce, deviceId);
}

Result<Bytes32> DeviceHostProof(std::span<const std::uint8_t> secret, std::span<const std::uint8_t> deviceId,
                                const Bytes32& hostNonce, const Bytes32& clientNonce) {
    return DeviceProof(secret, "OrbitStream/v2/device-host-proof", clientNonce, hostNonce, deviceId);
}

Result<Bytes32> ClientProof(const SessionCode& code, const Bytes32& hostNonce, const Bytes32& clientNonce) {
    return Proof(code, "OrbitStream/v1/client-proof", hostNonce, clientNonce);
}

Result<Bytes32> HostProof(const SessionCode& code, const Bytes32& hostNonce, const Bytes32& clientNonce) {
    return Proof(code, "OrbitStream/v1/host-proof", clientNonce, hostNonce);
}

}  // namespace orbit::security
