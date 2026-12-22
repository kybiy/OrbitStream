#include "security/SecretStore.h"

#include <windows.h>
#include <dpapi.h>
#include <wincrypt.h>

#include <chrono>

#include "security/Crypto.h"

namespace orbit::security {
namespace {
constexpr char kEntropy[] = "OrbitStream device secret v1";
}

Result<std::vector<std::uint8_t>> ProtectForCurrentUser(std::span<const std::uint8_t> plain) {
    DATA_BLOB in{static_cast<DWORD>(plain.size()), const_cast<BYTE*>(plain.data())};
    DATA_BLOB entropy{sizeof(kEntropy) - 1, reinterpret_cast<BYTE*>(const_cast<char*>(kEntropy))};
    DATA_BLOB out{};
    if (!::CryptProtectData(&in, L"OrbitStream", &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return MakeError(ErrorCode::Internal, "CryptProtectData failed", static_cast<long>(::GetLastError()));
    }
    std::vector<std::uint8_t> blob(out.pbData, out.pbData + out.cbData);
    ::LocalFree(out.pbData);
    return blob;
}

Result<std::vector<std::uint8_t>> UnprotectForCurrentUser(std::span<const std::uint8_t> blob) {
    DATA_BLOB in{static_cast<DWORD>(blob.size()), const_cast<BYTE*>(blob.data())};
    DATA_BLOB entropy{sizeof(kEntropy) - 1, reinterpret_cast<BYTE*>(const_cast<char*>(kEntropy))};
    DATA_BLOB out{};
    if (!::CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return MakeError(ErrorCode::PermissionDenied,
                         "stored secret cannot be decrypted (other Windows account or computer)",
                         static_cast<long>(::GetLastError()));
    }
    std::vector<std::uint8_t> plain(out.pbData, out.pbData + out.cbData);
    SecureZero(out.pbData, out.cbData);
    ::LocalFree(out.pbData);
    return plain;
}

std::string Base64Encode(std::span<const std::uint8_t> data) {
    if (data.empty()) return {};
    DWORD len = 0;
    const DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
    ::CryptBinaryToStringA(data.data(), static_cast<DWORD>(data.size()), flags, nullptr, &len);
    std::string s(len, '\0');
    ::CryptBinaryToStringA(data.data(), static_cast<DWORD>(data.size()), flags, s.data(), &len);
    s.resize(len);
    return s;
}

Result<std::vector<std::uint8_t>> Base64Decode(std::string_view text) {
    DWORD len = 0;
    if (!::CryptStringToBinaryA(text.data(), static_cast<DWORD>(text.size()), CRYPT_STRING_BASE64, nullptr, &len, nullptr,
                                nullptr)) {
        return MakeError(ErrorCode::InvalidArgument, "invalid base64");
    }
    std::vector<std::uint8_t> out(len);
    if (!::CryptStringToBinaryA(text.data(), static_cast<DWORD>(text.size()), CRYPT_STRING_BASE64, out.data(), &len,
                                nullptr, nullptr)) {
        return MakeError(ErrorCode::InvalidArgument, "invalid base64");
    }
    out.resize(len);
    return out;
}

std::string HexLower(std::span<const std::uint8_t> data) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string s;
    s.reserve(data.size() * 2);
    for (auto b : data) {
        s.push_back(kHex[b >> 4]);
        s.push_back(kHex[b & 15]);
    }
    return s;
}

Result<std::vector<std::uint8_t>> HexDecode(std::string_view text) {
    if (text.size() % 2) return MakeError(ErrorCode::InvalidArgument, "odd hex length");
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<std::uint8_t> out(text.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i) {
        const int hi = nib(text[2 * i]), lo = nib(text[2 * i + 1]);
        if (hi < 0 || lo < 0) return MakeError(ErrorCode::InvalidArgument, "invalid hex");
        out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return out;
}

bool IsZero(std::span<const std::uint8_t> data) noexcept {
    std::uint8_t acc = 0;
    for (auto b : data) acc |= b;
    return acc == 0;
}

std::int64_t UnixNow() noexcept {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

}  // namespace orbit::security
