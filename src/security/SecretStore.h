#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"

namespace orbit::security {

using DeviceId = std::array<std::uint8_t, 16>;

// DPAPI (CryptProtectData, current user, no UI): secrets written to configuration files are
// always encrypted for the Windows account; a copied file is useless on another account/PC.
[[nodiscard]] Result<std::vector<std::uint8_t>> ProtectForCurrentUser(std::span<const std::uint8_t> plain);
[[nodiscard]] Result<std::vector<std::uint8_t>> UnprotectForCurrentUser(std::span<const std::uint8_t> blob);

[[nodiscard]] std::string Base64Encode(std::span<const std::uint8_t> data);
[[nodiscard]] Result<std::vector<std::uint8_t>> Base64Decode(std::string_view text);

[[nodiscard]] std::string HexLower(std::span<const std::uint8_t> data);
[[nodiscard]] Result<std::vector<std::uint8_t>> HexDecode(std::string_view text);

[[nodiscard]] bool IsZero(std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] std::int64_t UnixNow() noexcept;

}  // namespace orbit::security
