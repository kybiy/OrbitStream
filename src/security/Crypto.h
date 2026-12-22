#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"

namespace orbit::security {

using Bytes32 = std::array<std::uint8_t, 32>;

// Cryptographically secure random bytes (Windows CNG BCryptGenRandom).
[[nodiscard]] Status RandomBytes(std::span<std::uint8_t> out);

// HMAC-SHA256 via Windows CNG. No custom cryptography anywhere in OrbitStream.
[[nodiscard]] Result<Bytes32> HmacSha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> message);
[[nodiscard]] Result<Bytes32> Sha256(std::span<const std::uint8_t> data);

// Compares without early exit so timing does not reveal the mismatch position.
[[nodiscard]] bool ConstantTimeEqual(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept;

// Overwrites memory in a way the optimiser cannot remove.
void SecureZero(void* data, std::size_t size) noexcept;

// A per-run session code shown by the host and typed into the client.
// 120 random bits, rendered as 6 groups of 4 Crockford base-32 characters.
// The pairing code: 120 random bits shown as 24 Crockford base-32 characters in groups of four,
// e.g. "7K3Q-M9XD-2HFR-W8PA-4N6T-ZBEC" (29 characters with the dashes). Case-insensitive; O = 0, I/L = 1.
inline constexpr std::size_t kSessionCodeChars = 24;
inline constexpr std::string_view kSessionCodePlaceholder = "XXXX-XXXX-XXXX-XXXX-XXXX-XXXX";
enum class SessionCodeProblem : std::uint8_t { None, Empty, TooShort, TooLong, InvalidCharacter };
struct SessionCodeCheck {
    SessionCodeProblem problem = SessionCodeProblem::Empty;
    std::size_t count = 0;    // code characters found (separators excluded)
    char badChar = 0;         // with InvalidCharacter
    std::string canonical;    // upper-case, grouped "XXXX-XXXX-..." (secret: never log it)
};
// Validates what the user typed or pasted without creating a key (used for live form feedback).
[[nodiscard]] SessionCodeCheck CheckSessionCode(std::string_view text);

class SessionCode {
public:
    static Result<SessionCode> Generate();
    // Accepts the displayed form case-insensitively, with or without dashes/spaces.
    static Result<SessionCode> Parse(std::string_view text);
    ~SessionCode();
    SessionCode(const SessionCode&) = default;
    SessionCode& operator=(const SessionCode&) = default;
    SessionCode(SessionCode&&) noexcept = default;
    SessionCode& operator=(SessionCode&&) noexcept = default;

    [[nodiscard]] std::string Display() const;  // only for showing to the local user — never log it
    [[nodiscard]] std::span<const std::uint8_t> Key() const noexcept { return key_; }

private:
    SessionCode() = default;
    std::array<std::uint8_t, 15> key_{};
};

}  // namespace orbit::security
