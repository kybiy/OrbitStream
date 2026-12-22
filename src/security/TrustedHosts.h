#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "core/Result.h"
#include "security/Crypto.h"
#include "security/SecretStore.h"

namespace orbit::security {

// Client-side list of hosts the user chose to trust: address, port, pinned certificate
// fingerprint (public) and, after the first pairing, the device credential the host issued
// (DPAPI-encrypted for this Windows account; never logged, never in plaintext).
struct TrustedHost {
    std::string name;  // friendly name (defaults to the address)
    std::string address;
    std::uint16_t port = 0;
    std::string fingerprintHex;
    std::string deviceIdHex;
    std::string secretBlobB64;
    std::int64_t expiresUnix = 0;
    // R8.1: how this host is reached. A Mode B host (rendezvousUrl + room) reconnects without any code.
    bool directP2p = false;      // connection_mode = direct-p2p | tcp-tls
    std::string rendezvousUrl;   // Mode B only
    std::string rendezvousRoom;  // Mode B only

    [[nodiscard]] bool OneClickDirect() const noexcept { return directP2p && !rendezvousUrl.empty() && !rendezvousRoom.empty(); }
    [[nodiscard]] bool HasCredential() const noexcept { return !deviceIdHex.empty() && !secretBlobB64.empty(); }
};

struct DeviceCredentialPlain {
    DeviceId deviceId{};
    Bytes32 secret{};
};

class TrustedHosts {
public:
    static Result<std::filesystem::path> DefaultPath();  // %LOCALAPPDATA%\OrbitStream\trusted_hosts.conf

    [[nodiscard]] Status Load(const std::filesystem::path& path);
    [[nodiscard]] Status Save(const std::filesystem::path& path) const;

    [[nodiscard]] std::optional<TrustedHost> Find(std::string_view address, std::uint16_t port) const;
    void Upsert(TrustedHost host);
    void ForgetCredential(std::string_view address, std::uint16_t port);
    // Forgets the host entirely (identity pin and credential). Returns false if it was not trusted.
    bool Remove(std::string_view address, std::uint16_t port);
    [[nodiscard]] const std::vector<TrustedHost>& List() const noexcept { return hosts_; }

    // Encrypts and attaches a credential received from the host.
    [[nodiscard]] static Status AttachCredential(TrustedHost& host, const DeviceId& id, const Bytes32& secret,
                                                 std::int64_t expiresUnix);
    // Decrypts the credential (nullopt when absent, expired or not decryptable on this account).
    [[nodiscard]] static std::optional<DeviceCredentialPlain> Credential(const TrustedHost& host, std::int64_t nowUnix);

private:
    std::vector<TrustedHost> hosts_;
};

}  // namespace orbit::security
