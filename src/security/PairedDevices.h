#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"
#include "security/Crypto.h"
#include "security/SecretStore.h"

namespace orbit::security {

struct PairedDevice {
    std::string id;              // 32 hex chars (random device id). R2 legacy entries: the client name.
    std::string label;           // friendly name, editable on the host
    std::string fingerprintHex;  // host identity the device was paired with
    bool revoked = false;
    std::string secretBlobB64;   // DPAPI-protected device secret; empty for legacy entries
    std::int64_t createdUnix = 0, lastSeenUnix = 0, expiresUnix = 0;
};

struct IssuedDevice {
    DeviceId id{};
    Bytes32 secret{};
    std::int64_t expiresUnix = 0;
};

// Host-side paired device registry & revocation list.
// A device is issued a random 256-bit secret over TLS after its first pairing (session code +
// local consent). The secret is stored DPAPI-encrypted, never logged, and authenticates later
// connections by HMAC challenge-response. Unused devices expire (sliding); any device can be
// revoked (by id, never by the client-chosen name).
class PairedDevices {
public:
    static constexpr std::int64_t kIdleExpirySec = 90LL * 24 * 3600;

    [[nodiscard]] Result<IssuedDevice> Issue(std::string label, std::string hostFingerprintHex, std::int64_t nowUnix);
    // Secret of an active (known, not revoked, not expired) device.
    [[nodiscard]] std::optional<Bytes32> ActiveSecret(const DeviceId& id, std::int64_t nowUnix) const;
    void Touch(const DeviceId& id, std::int64_t nowUnix);
    [[nodiscard]] Status Rename(std::string_view id, std::string label);
    [[nodiscard]] Status Remove(std::string_view id);
    [[nodiscard]] std::size_t Size() const;

    static Result<std::filesystem::path> DefaultPath();

    [[nodiscard]] Status Load(const std::filesystem::path& path);
    [[nodiscard]] Status Save(const std::filesystem::path& path) const;

    void RecordOrUpdate(std::string id, std::string label, std::string fingerprintHex = {});
    [[nodiscard]] bool IsRevoked(std::string_view id) const;
    [[nodiscard]] Status SetRevoked(std::string_view id, bool revoked);
    [[nodiscard]] std::vector<PairedDevice> List() const;

private:
    mutable std::mutex mutex_;
    std::vector<PairedDevice> devices_;
};

}  // namespace orbit::security
