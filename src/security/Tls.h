#pragma once

#include <stop_token>
#include <windows.h>
#include <wincrypt.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

// Accepts net::ByteStream in TlsChannel::Accept/Connect so orbit_security has no dependency on orbit_network.
#include "core/ByteStream.h"

#include "core/Result.h"

namespace orbit::security {

// Formats a 32-byte SHA-256 fingerprint as 64 uppercase hex digits (no colons).
[[nodiscard]] std::string FormatFingerprintHex(std::span<const std::uint8_t, 32> digest);
// Parses 64 hex chars (allowing ':' or spaces as visual separators).
[[nodiscard]] Result<std::array<std::uint8_t, 32>> ParseFingerprintHex(std::string_view text);

// Self-signed X.509 certificate for Windows Schannel TLS (ephemeral for tests, persistent for the host).
// Uses Microsoft Software Key Storage Provider (CNG) silently so no admin rights,
// personal cert stores, smart cards, or interactive credential prompts are ever used.
class TlsIdentity {
public:
    static Result<std::shared_ptr<TlsIdentity>> CreateSelfSigned(std::wstring_view subjectCn = L"OrbitStream Host");
    // Stable host identity: non-exportable RSA key persisted in the user's Microsoft Software KSP and
    // its public self-signed certificate in certFile. Same fingerprint across restarts.
    static constexpr std::wstring_view kHostKeyName = L"OrbitStream-Host-Identity-v1";
    static Result<std::shared_ptr<TlsIdentity>> LoadOrCreatePersistent(const std::filesystem::path& certFile,
                                                                       std::wstring_view keyName = kHostKeyName,
                                                                       std::wstring_view subjectCn = L"OrbitStream Host");
    // Explicit "reset host identity": every paired client will see an identity-change warning.
    static Status DeletePersistent(const std::filesystem::path& certFile, std::wstring_view keyName = kHostKeyName);
    // %LOCALAPPDATA%\OrbitStream\host_identity.cer (public certificate only).
    static Result<std::filesystem::path> DefaultHostCertPath();
    ~TlsIdentity();
    TlsIdentity(const TlsIdentity&) = delete;
    TlsIdentity& operator=(const TlsIdentity&) = delete;

    [[nodiscard]] PCCERT_CONTEXT CertContext() const noexcept;
    [[nodiscard]] const std::array<std::uint8_t, 32>& FingerprintBytes() const noexcept { return fingerprint_; }
    [[nodiscard]] std::string FingerprintHex() const;

private:
    struct Impl;
    TlsIdentity() = default;
    std::unique_ptr<Impl> impl_;
    std::array<std::uint8_t, 32> fingerprint_{};
};

// Encrypted stream over a TcpSocket backed by Windows Schannel SSPI (TLS 1.2 / 1.3).
class TlsChannel : public net::ByteStream {
public:
    static Result<std::unique_ptr<TlsChannel>> Accept(std::unique_ptr<net::ByteStream> transport,
                                                      const TlsIdentity& identity, std::uint32_t timeoutMs, std::stop_token stop = {});
    static Result<std::unique_ptr<TlsChannel>> Connect(
        std::unique_ptr<net::ByteStream> transport, std::optional<std::array<std::uint8_t, 32>> expectedFingerprint,
        std::uint32_t timeoutMs, std::stop_token stop = {});

    ~TlsChannel() override;
    TlsChannel(const TlsChannel&) = delete;
    TlsChannel& operator=(const TlsChannel&) = delete;

    [[nodiscard]] Status SendAll(std::initializer_list<std::span<const std::uint8_t>> parts) override;
    [[nodiscard]] Result<std::size_t> Receive(std::span<std::uint8_t> buffer, std::uint32_t timeoutMs) override;
    void Shutdown() noexcept override;

    [[nodiscard]] std::array<std::uint8_t, 32> PeerFingerprint() const noexcept { return peerFingerprint_; }
    [[nodiscard]] const std::string& ProtocolVersionName() const noexcept { return protocolVersion_; }

private:
    struct Impl;
    TlsChannel() = default;
    std::unique_ptr<Impl> impl_;
    std::array<std::uint8_t, 32> peerFingerprint_{};
    std::string protocolVersion_;
};

}  // namespace orbit::security
