#include "security/Crypto.h"

#include <windows.h>
#include <bcrypt.h>

#include <format>

#include <format>

namespace orbit::security {
namespace {

constexpr char kAlphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";  // Crockford base-32 (no I, L, O, U)

int DecodeChar(char c) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    if (c == 'O') c = '0';
    if (c == 'I' || c == 'L') c = '1';
    for (int i = 0; i < 32; ++i) {
        if (kAlphabet[i] == c) return i;
    }
    return -1;
}

Result<Bytes32> Hash(std::span<const std::uint8_t> key, std::span<const std::uint8_t> message, bool hmac) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    NTSTATUS st = ::BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, hmac ? BCRYPT_ALG_HANDLE_HMAC_FLAG : 0);
    if (!BCRYPT_SUCCESS(st)) return MakeError(ErrorCode::Internal, "BCryptOpenAlgorithmProvider(SHA256)", st);
    BCRYPT_HASH_HANDLE h = nullptr;
    Bytes32 out{};
    st = ::BCryptCreateHash(alg, &h, nullptr, 0, hmac ? const_cast<PUCHAR>(key.data()) : nullptr,
                            hmac ? static_cast<ULONG>(key.size()) : 0, 0);
    if (BCRYPT_SUCCESS(st)) st = ::BCryptHashData(h, const_cast<PUCHAR>(message.data()), static_cast<ULONG>(message.size()), 0);
    if (BCRYPT_SUCCESS(st)) st = ::BCryptFinishHash(h, out.data(), static_cast<ULONG>(out.size()), 0);
    if (h) ::BCryptDestroyHash(h);
    ::BCryptCloseAlgorithmProvider(alg, 0);
    if (!BCRYPT_SUCCESS(st)) return MakeError(ErrorCode::Internal, "BCrypt hash failed", st);
    return out;
}

}  // namespace

Status RandomBytes(std::span<std::uint8_t> out) {
    const NTSTATUS st = ::BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (!BCRYPT_SUCCESS(st)) return MakeError(ErrorCode::Internal, "BCryptGenRandom failed", st);
    return Ok();
}

Result<Bytes32> HmacSha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> message) {
    if (key.empty()) return MakeError(ErrorCode::InvalidArgument, "empty HMAC key");
    return Hash(key, message, true);
}

Result<Bytes32> Sha256(std::span<const std::uint8_t> data) { return Hash({}, data, false); }

bool ConstantTimeEqual(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept {
    if (a.size() != b.size()) return false;
    volatile std::uint8_t diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) diff = static_cast<std::uint8_t>(diff | (a[i] ^ b[i]));
    return diff == 0;
}

void SecureZero(void* data, std::size_t size) noexcept { ::SecureZeroMemory(data, size); }

Result<SessionCode> SessionCode::Generate() {
    SessionCode c;
    ORBIT_TRY(RandomBytes(c.key_));
    return c;
}

SessionCode::~SessionCode() { SecureZero(key_.data(), key_.size()); }

std::string SessionCode::Display() const {
    // 15 bytes = 120 bits = 24 base-32 characters.
    std::string chars;
    std::uint32_t buffer = 0;
    int bits = 0;
    for (const auto b : key_) {
        buffer = (buffer << 8) | b;
        bits += 8;
        while (bits >= 5) {
            chars += kAlphabet[(buffer >> (bits - 5)) & 31];
            bits -= 5;
        }
    }
    std::string out;
    for (std::size_t i = 0; i < chars.size(); ++i) {
        if (i && i % 4 == 0) out += '-';
        out += chars[i];
    }
    return out;
}

SessionCodeCheck CheckSessionCode(std::string_view text) {
    SessionCodeCheck r;
    // Surrounding whitespace (often added by a clipboard paste) is ignored; inside the code only the
    // separators shown by the host ('-' and ' ') are skipped. Anything else is reported, not dropped.
    auto blank = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
    while (!text.empty() && blank(text.front())) text.remove_prefix(1);
    while (!text.empty() && blank(text.back())) text.remove_suffix(1);
    for (const char ch : text) {
        if (ch == '-' || ch == ' ') continue;
        if (DecodeChar(ch) < 0) {
            r.problem = SessionCodeProblem::InvalidCharacter;
            r.badChar = ch;
            return r;
        }
        r.canonical += kAlphabet[DecodeChar(ch)];
    }
    r.count = r.canonical.size();
    if (r.count == 0) r.problem = SessionCodeProblem::Empty;
    else if (r.count < kSessionCodeChars) r.problem = SessionCodeProblem::TooShort;
    else if (r.count > kSessionCodeChars) r.problem = SessionCodeProblem::TooLong;
    else r.problem = SessionCodeProblem::None;
    std::string grouped;
    for (std::size_t i = 0; i < r.canonical.size(); ++i) {
        if (i && i % 4 == 0) grouped += '-';
        grouped += r.canonical[i];
    }
    SecureZero(r.canonical.data(), r.canonical.size());
    r.canonical = std::move(grouped);
    return r;
}

Result<SessionCode> SessionCode::Parse(std::string_view text) {
    SessionCodeCheck check = CheckSessionCode(text);
    switch (check.problem) {
        case SessionCodeProblem::Empty: return MakeError(ErrorCode::InvalidArgument, "session code is empty");
        case SessionCodeProblem::InvalidCharacter:
            return MakeError(ErrorCode::InvalidArgument,
                             std::format("session code contains an invalid character (code {})", static_cast<unsigned char>(check.badChar)));
        case SessionCodeProblem::TooShort:
        case SessionCodeProblem::TooLong:
            return MakeError(ErrorCode::InvalidArgument,
                             std::format("session code must have {} characters (got {})", kSessionCodeChars, check.count));
        case SessionCodeProblem::None: break;
    }
    SessionCode c;
    std::uint32_t buffer = 0;
    int bits = 0;
    std::size_t outIndex = 0;
    for (const char ch : check.canonical) {
        if (ch == '-') continue;
        buffer = (buffer << 5) | static_cast<std::uint32_t>(DecodeChar(ch));
        bits += 5;
        if (bits >= 8) {
            c.key_[outIndex++] = static_cast<std::uint8_t>((buffer >> (bits - 8)) & 0xFF);
            bits -= 8;
        }
    }
    SecureZero(check.canonical.data(), check.canonical.size());
    buffer = 0;
    return c;
}

}  // namespace orbit::security
