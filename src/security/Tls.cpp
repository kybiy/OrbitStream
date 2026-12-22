#include "security/Tls.h"

#define SECURITY_WIN32
#include <windows.h>
#include <ncrypt.h>
#include <schannel.h>
#include <sspi.h>
#include <wincrypt.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <vector>

#include "core/Clock.h"
#include "core/Log.h"
#include "platform/Win32.h"
#include "security/Crypto.h"

namespace orbit::security {

std::string FormatFingerprintHex(std::span<const std::uint8_t, 32> digest) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(64);
    for (std::uint8_t b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

Result<std::array<std::uint8_t, 32>> ParseFingerprintHex(std::string_view text) {
    std::string clean;
    clean.reserve(64);
    for (char c : text) {
        if (c == ':' || c == ' ' || c == '-' || c == '\t') continue;
        clean.push_back(c);
    }
    if (clean.size() != 64) {
        return MakeError(ErrorCode::InvalidArgument, "TLS certificate fingerprint must be 64 hex characters (SHA-256)");
    }
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        return -1;
    };
    std::array<std::uint8_t, 32> out{};
    for (std::size_t i = 0; i < 32; ++i) {
        const int hi = nibble(clean[i * 2]);
        const int lo = nibble(clean[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return MakeError(ErrorCode::InvalidArgument, "TLS certificate fingerprint contains non-hex characters");
        }
        out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return out;
}

// ---- TlsIdentity -----------------------------------------------------------

struct TlsIdentity::Impl {
    std::wstring keyName;
    NCRYPT_PROV_HANDLE ksp = 0;
    NCRYPT_KEY_HANDLE key = 0;
    bool finalized = false;
    bool persistent = false;  // host identity: the key outlives the process (never deleted here)
    HCERTSTORE store = nullptr;
    PCCERT_CONTEXT cert = nullptr;

    ~Impl() {
        if (cert) ::CertFreeCertificateContext(cert);
        if (store) ::CertCloseStore(store, 0);
        if (key) {
            if (finalized && !persistent) {
                if (::NCryptDeleteKey(key, NCRYPT_SILENT_FLAG) != ERROR_SUCCESS) {
                    ::NCryptFreeObject(key);
                }
            } else {
                ::NCryptFreeObject(key);
            }
        }
        if (ksp) ::NCryptFreeObject(ksp);
    }
};

TlsIdentity::~TlsIdentity() = default;

PCCERT_CONTEXT TlsIdentity::CertContext() const noexcept { return impl_ ? impl_->cert : nullptr; }

std::string TlsIdentity::FingerprintHex() const { return FormatFingerprintHex(fingerprint_); }

Result<std::shared_ptr<TlsIdentity>> TlsIdentity::CreateSelfSigned(std::wstring_view subjectCn) {
    auto id = std::shared_ptr<TlsIdentity>(new TlsIdentity());
    id->impl_ = std::make_unique<Impl>();

    std::array<std::uint8_t, 8> rnd{};
    ORBIT_TRY(RandomBytes(rnd));
    std::string hex;
    for (std::uint8_t b : rnd) hex += std::format("{:02x}", b);
    id->impl_->keyName = L"OrbitStreamTls_" + platform::Utf8ToWide(hex);

    SECURITY_STATUS st = ::NCryptOpenStorageProvider(&id->impl_->ksp, MS_KEY_STORAGE_PROVIDER, 0);
    if (st != ERROR_SUCCESS) {
        return MakeError(ErrorCode::Internal, "NCryptOpenStorageProvider(MS_KEY_STORAGE_PROVIDER) failed",
                         static_cast<long>(st));
    }

    // Named temporary software key strictly inside Microsoft Software KSP so lsass/Schannel
    // can access it out-of-process without ever invoking smart card or interactive prompts.
    st = ::NCryptCreatePersistedKey(id->impl_->ksp, &id->impl_->key, BCRYPT_RSA_ALGORITHM,
                                    id->impl_->keyName.c_str(), 0, NCRYPT_OVERWRITE_KEY_FLAG);
    if (st != ERROR_SUCCESS) {
        return MakeError(ErrorCode::Internal, "NCryptCreatePersistedKey(MS_KEY_STORAGE_PROVIDER) failed",
                         static_cast<long>(st));
    }

    DWORD keyBits = 2048;
    st = ::NCryptSetProperty(id->impl_->key, NCRYPT_LENGTH_PROPERTY, reinterpret_cast<PBYTE>(&keyBits),
                             sizeof(keyBits), 0);
    if (st != ERROR_SUCCESS) {
        return MakeError(ErrorCode::Internal, "NCryptSetProperty(NCRYPT_LENGTH_PROPERTY) failed", static_cast<long>(st));
    }

    DWORD keyUsage = NCRYPT_ALLOW_SIGNING_FLAG | NCRYPT_ALLOW_DECRYPT_FLAG;
    st = ::NCryptSetProperty(id->impl_->key, NCRYPT_KEY_USAGE_PROPERTY, reinterpret_cast<PBYTE>(&keyUsage),
                             sizeof(keyUsage), 0);
    if (st != ERROR_SUCCESS) {
        return MakeError(ErrorCode::Internal, "NCryptSetProperty(NCRYPT_KEY_USAGE_PROPERTY) failed",
                         static_cast<long>(st));
    }

    NCRYPT_UI_POLICY uiPolicy{1, 0, nullptr, nullptr, nullptr};
    st = ::NCryptSetProperty(id->impl_->key, NCRYPT_UI_POLICY_PROPERTY, reinterpret_cast<PBYTE>(&uiPolicy),
                             sizeof(uiPolicy), 0);
    if (st != ERROR_SUCCESS) {
        return MakeError(ErrorCode::Internal, "NCryptSetProperty(NCRYPT_UI_POLICY_PROPERTY) failed",
                         static_cast<long>(st));
    }

    st = ::NCryptFinalizeKey(id->impl_->key, NCRYPT_SILENT_FLAG);
    if (st != ERROR_SUCCESS) {
        return MakeError(ErrorCode::Internal, "NCryptFinalizeKey(NCRYPT_SILENT_FLAG) failed", static_cast<long>(st));
    }
    id->impl_->finalized = true;

    const std::wstring x500 = L"CN=" + std::wstring(subjectCn);
    DWORD encodedSize = 0;
    if (!::CertStrToNameW(X509_ASN_ENCODING, x500.c_str(), CERT_X500_NAME_STR, nullptr, nullptr, &encodedSize, nullptr)) {
        return MakeError(ErrorCode::Internal, "CertStrToNameW size query failed", static_cast<long>(::GetLastError()));
    }
    std::vector<BYTE> encodedName(encodedSize);
    if (!::CertStrToNameW(X509_ASN_ENCODING, x500.c_str(), CERT_X500_NAME_STR, nullptr, encodedName.data(), &encodedSize,
                          nullptr)) {
        return MakeError(ErrorCode::Internal, "CertStrToNameW failed", static_cast<long>(::GetLastError()));
    }
    CERT_NAME_BLOB subjectBlob{encodedSize, encodedName.data()};

    SYSTEMTIME from{}, to{};
    ::GetSystemTime(&from);
    to = from;
    to.wYear += 1;

    CRYPT_KEY_PROV_INFO kpi{};
    kpi.pwszContainerName = id->impl_->keyName.data();
    kpi.pwszProvName = const_cast<LPWSTR>(MS_KEY_STORAGE_PROVIDER);
    kpi.dwProvType = 0;
    kpi.dwFlags = CRYPT_SILENT;
    kpi.dwKeySpec = 0;

    CRYPT_ALGORITHM_IDENTIFIER sigAlg{};
    sigAlg.pszObjId = const_cast<LPSTR>(szOID_RSA_SHA256RSA);

    PCCERT_CONTEXT rawCert = ::CertCreateSelfSignCertificate(
        static_cast<HCRYPTPROV_OR_NCRYPT_KEY_HANDLE>(id->impl_->key), &subjectBlob, 0, &kpi, &sigAlg, &from, &to, nullptr);
    if (!rawCert) {
        return MakeError(ErrorCode::Internal, "CertCreateSelfSignCertificate failed", static_cast<long>(::GetLastError()));
    }

    id->impl_->store = ::CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, nullptr);
    if (!id->impl_->store) {
        ::CertFreeCertificateContext(rawCert);
        return MakeError(ErrorCode::Internal, "CertOpenStore(MEMORY) failed", static_cast<long>(::GetLastError()));
    }
    if (!::CertAddCertificateContextToStore(id->impl_->store, rawCert, CERT_STORE_ADD_ALWAYS, &id->impl_->cert)) {
        ::CertFreeCertificateContext(rawCert);
        return MakeError(ErrorCode::Internal, "CertAddCertificateContextToStore failed", static_cast<long>(::GetLastError()));
    }
    ::CertFreeCertificateContext(rawCert);

    CERT_KEY_CONTEXT keyCtx{};
    keyCtx.cbSize = sizeof(keyCtx);
    keyCtx.hNCryptKey = id->impl_->key;
    keyCtx.dwKeySpec = CERT_NCRYPT_KEY_SPEC;
    if (!::CertSetCertificateContextProperty(id->impl_->cert, CERT_KEY_CONTEXT_PROP_ID,
                                           CERT_STORE_NO_CRYPT_RELEASE_FLAG, &keyCtx)) {
        return MakeError(ErrorCode::Internal, "CertSetCertificateContextProperty(KEY_CONTEXT) failed",
                         static_cast<long>(::GetLastError()));
    }

    auto digest = Sha256(std::span<const std::uint8_t>(id->impl_->cert->pbCertEncoded, id->impl_->cert->cbCertEncoded));
    if (!digest) return std::unexpected(digest.error());
    id->fingerprint_ = *digest;

    ORBIT_LOG_INFO("tls", "created silent software CNG RSA-2048 certificate (sha256={})", id->FingerprintHex());
    return id;
}

// ---- Persistent host identity ---------------------------------------------------------------
//
// The RSA key lives in the Microsoft Software Key Storage Provider of the current user
// (protected by Windows/DPAPI, non-exportable, silent: never a smart card, never a PIN or
// consent prompt, no admin rights). Only the PUBLIC self-signed certificate is written to
// disk so the fingerprint stays stable across restarts and clients can pin it.

namespace {

Status SetKeyProperty(NCRYPT_KEY_HANDLE key, LPCWSTR name, const void* value, DWORD size, std::string_view what) {
    const SECURITY_STATUS st = ::NCryptSetProperty(key, name, reinterpret_cast<PBYTE>(const_cast<void*>(value)), size, 0);
    if (st != ERROR_SUCCESS) return MakeError(ErrorCode::Internal, std::format("NCryptSetProperty({}) failed", what), static_cast<long>(st));
    return Ok();
}

Result<std::vector<BYTE>> ReadAll(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return MakeError(ErrorCode::NotFound, "host identity certificate not found");
    std::vector<BYTE> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (data.empty() || data.size() > 64 * 1024) return MakeError(ErrorCode::ProtocolError, "host identity certificate is invalid");
    return data;
}

bool CertMatchesKey(PCCERT_CONTEXT cert, NCRYPT_KEY_HANDLE key) {
    DWORD size = 0;
    if (!::CryptExportPublicKeyInfoEx(key, 0, X509_ASN_ENCODING, const_cast<LPSTR>(szOID_RSA_RSA), 0, nullptr, nullptr, &size)) {
        return false;
    }
    std::vector<BYTE> buf(size);
    auto* info = reinterpret_cast<PCERT_PUBLIC_KEY_INFO>(buf.data());
    if (!::CryptExportPublicKeyInfoEx(key, 0, X509_ASN_ENCODING, const_cast<LPSTR>(szOID_RSA_RSA), 0, nullptr, info, &size)) {
        return false;
    }
    return ::CertComparePublicKeyInfo(X509_ASN_ENCODING, info, &cert->pCertInfo->SubjectPublicKeyInfo) != FALSE;
}

}  // namespace

Result<std::shared_ptr<TlsIdentity>> TlsIdentity::LoadOrCreatePersistent(const std::filesystem::path& certFile,
                                                                         std::wstring_view keyName,
                                                                         std::wstring_view subjectCn) {
    auto id = std::shared_ptr<TlsIdentity>(new TlsIdentity());
    id->impl_ = std::make_unique<Impl>();
    id->impl_->persistent = true;
    id->impl_->keyName = std::wstring(keyName);

    SECURITY_STATUS st = ::NCryptOpenStorageProvider(&id->impl_->ksp, MS_KEY_STORAGE_PROVIDER, 0);
    if (st != ERROR_SUCCESS) {
        return MakeError(ErrorCode::Internal, "NCryptOpenStorageProvider(MS_KEY_STORAGE_PROVIDER) failed", static_cast<long>(st));
    }
    bool created = false;
    st = ::NCryptOpenKey(id->impl_->ksp, &id->impl_->key, id->impl_->keyName.c_str(), 0, NCRYPT_SILENT_FLAG);
    if (st == NTE_BAD_KEYSET) {
        st = ::NCryptCreatePersistedKey(id->impl_->ksp, &id->impl_->key, BCRYPT_RSA_ALGORITHM, id->impl_->keyName.c_str(), 0, 0);
        if (st != ERROR_SUCCESS) {
            return MakeError(ErrorCode::Internal, "NCryptCreatePersistedKey(host identity) failed", static_cast<long>(st));
        }
        const DWORD bits = 3072;
        const DWORD usage = NCRYPT_ALLOW_SIGNING_FLAG | NCRYPT_ALLOW_DECRYPT_FLAG;
        const DWORD exportPolicy = 0;  // non-exportable
        const NCRYPT_UI_POLICY ui{1, 0, nullptr, nullptr, nullptr};
        ORBIT_TRY(SetKeyProperty(id->impl_->key, NCRYPT_LENGTH_PROPERTY, &bits, sizeof(bits), "length"));
        ORBIT_TRY(SetKeyProperty(id->impl_->key, NCRYPT_KEY_USAGE_PROPERTY, &usage, sizeof(usage), "key usage"));
        ORBIT_TRY(SetKeyProperty(id->impl_->key, NCRYPT_EXPORT_POLICY_PROPERTY, &exportPolicy, sizeof(exportPolicy), "export policy"));
        ORBIT_TRY(SetKeyProperty(id->impl_->key, NCRYPT_UI_POLICY_PROPERTY, &ui, sizeof(ui), "ui policy"));
        st = ::NCryptFinalizeKey(id->impl_->key, NCRYPT_SILENT_FLAG);
        if (st != ERROR_SUCCESS) {
            ::NCryptDeleteKey(id->impl_->key, NCRYPT_SILENT_FLAG);
            id->impl_->key = 0;
            return MakeError(ErrorCode::Internal, "NCryptFinalizeKey(host identity) failed", static_cast<long>(st));
        }
        created = true;
    } else if (st != ERROR_SUCCESS) {
        return MakeError(ErrorCode::Internal, "NCryptOpenKey(host identity) failed", static_cast<long>(st));
    }
    id->impl_->finalized = true;

    PCCERT_CONTEXT rawCert = nullptr;
    if (!created) {
        if (auto der = ReadAll(certFile)) {
            rawCert = ::CertCreateCertificateContext(X509_ASN_ENCODING, der->data(), static_cast<DWORD>(der->size()));
            if (rawCert && !CertMatchesKey(rawCert, id->impl_->key)) {
                ORBIT_LOG_WARN("tls", "stored host certificate does not match the host key; issuing a new one (fingerprint changes)");
                ::CertFreeCertificateContext(rawCert);
                rawCert = nullptr;
            }
        }
    }
    if (!rawCert) {
        const std::wstring x500 = L"CN=" + std::wstring(subjectCn);
        DWORD encodedSize = 0;
        if (!::CertStrToNameW(X509_ASN_ENCODING, x500.c_str(), CERT_X500_NAME_STR, nullptr, nullptr, &encodedSize, nullptr)) {
            return MakeError(ErrorCode::Internal, "CertStrToNameW size query failed", static_cast<long>(::GetLastError()));
        }
        std::vector<BYTE> encodedName(encodedSize);
        if (!::CertStrToNameW(X509_ASN_ENCODING, x500.c_str(), CERT_X500_NAME_STR, nullptr, encodedName.data(), &encodedSize, nullptr)) {
            return MakeError(ErrorCode::Internal, "CertStrToNameW failed", static_cast<long>(::GetLastError()));
        }
        CERT_NAME_BLOB subjectBlob{encodedSize, encodedName.data()};
        SYSTEMTIME from{}, to{};
        ::GetSystemTime(&from);
        from.wYear -= 1;  // tolerate clock skew between the two computers
        to = from;
        to.wYear += 21;   // long-lived pinned identity: renewal would change the fingerprint
        CRYPT_KEY_PROV_INFO kpi{};
        kpi.pwszContainerName = id->impl_->keyName.data();
        kpi.pwszProvName = const_cast<LPWSTR>(MS_KEY_STORAGE_PROVIDER);
        kpi.dwFlags = CRYPT_SILENT;
        CRYPT_ALGORITHM_IDENTIFIER sigAlg{};
        sigAlg.pszObjId = const_cast<LPSTR>(szOID_RSA_SHA256RSA);
        rawCert = ::CertCreateSelfSignCertificate(static_cast<HCRYPTPROV_OR_NCRYPT_KEY_HANDLE>(id->impl_->key), &subjectBlob, 0,
                                                  &kpi, &sigAlg, &from, &to, nullptr);
        if (!rawCert) {
            return MakeError(ErrorCode::Internal, "CertCreateSelfSignCertificate(host identity) failed", static_cast<long>(::GetLastError()));
        }
        std::error_code ec;
        if (certFile.has_parent_path()) std::filesystem::create_directories(certFile.parent_path(), ec);
        const auto tmp = std::filesystem::path(certFile).concat(L".tmp");
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(rawCert->pbCertEncoded), rawCert->cbCertEncoded);
            if (!out) {
                ::CertFreeCertificateContext(rawCert);
                return MakeError(ErrorCode::IoError, "cannot write the host identity certificate");
            }
        }
        std::filesystem::rename(tmp, certFile, ec);
        if (ec) {
            ::CertFreeCertificateContext(rawCert);
            return MakeError(ErrorCode::IoError, "cannot store the host identity certificate: " + ec.message());
        }
    }

    id->impl_->store = ::CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, nullptr);
    if (!id->impl_->store ||
        !::CertAddCertificateContextToStore(id->impl_->store, rawCert, CERT_STORE_ADD_ALWAYS, &id->impl_->cert)) {
        ::CertFreeCertificateContext(rawCert);
        return MakeError(ErrorCode::Internal, "cannot load the host identity certificate", static_cast<long>(::GetLastError()));
    }
    ::CertFreeCertificateContext(rawCert);
    // Schannel runs the private-key operations in lsass, which locates the key through
    // CERT_KEY_PROV_INFO (an in-process CERT_KEY_CONTEXT handle is not enough). A certificate
    // re-read from disk does not carry it, so always attach it (silent software KSP only).
    CRYPT_KEY_PROV_INFO provInfo{};
    provInfo.pwszContainerName = id->impl_->keyName.data();
    provInfo.pwszProvName = const_cast<LPWSTR>(MS_KEY_STORAGE_PROVIDER);
    provInfo.dwFlags = CRYPT_SILENT;
    if (!::CertSetCertificateContextProperty(id->impl_->cert, CERT_KEY_PROV_INFO_PROP_ID, 0, &provInfo)) {
        return MakeError(ErrorCode::Internal, "CertSetCertificateContextProperty(KEY_PROV_INFO) failed", static_cast<long>(::GetLastError()));
    }
    CERT_KEY_CONTEXT keyCtx{};
    keyCtx.cbSize = sizeof(keyCtx);
    keyCtx.hNCryptKey = id->impl_->key;
    keyCtx.dwKeySpec = CERT_NCRYPT_KEY_SPEC;
    if (!::CertSetCertificateContextProperty(id->impl_->cert, CERT_KEY_CONTEXT_PROP_ID, CERT_STORE_NO_CRYPT_RELEASE_FLAG, &keyCtx)) {
        return MakeError(ErrorCode::Internal, "CertSetCertificateContextProperty(KEY_CONTEXT) failed", static_cast<long>(::GetLastError()));
    }
    auto digest = Sha256(std::span<const std::uint8_t>(id->impl_->cert->pbCertEncoded, id->impl_->cert->cbCertEncoded));
    if (!digest) return std::unexpected(digest.error());
    id->fingerprint_ = *digest;
    ORBIT_LOG_INFO("tls", "{} persistent host identity (software CNG RSA-3072, sha256={})", created ? "created" : "loaded",
                   id->FingerprintHex());
    return id;
}

Result<std::filesystem::path> TlsIdentity::DefaultHostCertPath() {
    auto dir = platform::AppDataDirectory();
    if (!dir) return std::unexpected(dir.error());
    return *dir / L"host_identity.cer";
}

Status TlsIdentity::DeletePersistent(const std::filesystem::path& certFile, std::wstring_view keyName) {
    NCRYPT_PROV_HANDLE ksp = 0;
    if (::NCryptOpenStorageProvider(&ksp, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS) {
        NCRYPT_KEY_HANDLE key = 0;
        const std::wstring name(keyName);
        if (::NCryptOpenKey(ksp, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS) {
            if (::NCryptDeleteKey(key, NCRYPT_SILENT_FLAG) != ERROR_SUCCESS) ::NCryptFreeObject(key);
        }
        ::NCryptFreeObject(ksp);
    }
    std::error_code ec;
    std::filesystem::remove(certFile, ec);
    ORBIT_LOG_WARN("tls", "host identity deleted: paired clients must confirm the new fingerprint");
    return Ok();
}

// ---- TlsChannel ------------------------------------------------------------

struct TlsChannel::Impl {
    std::unique_ptr<net::ByteStream> transport;
    CredHandle cred{};
    bool hasCred = false;
    CtxtHandle ctx{};
    bool hasCtx = false;
    SecPkgContext_StreamSizes sizes{};

    std::mutex sendMutex;
    std::vector<std::uint8_t> cipherBuf;
    std::vector<std::uint8_t> plainBuf;
    std::size_t plainOffset = 0;

    ~Impl() {
        if (hasCtx) ::DeleteSecurityContext(&ctx);
        if (hasCred) ::FreeCredentialsHandle(&cred);
    }

    Status SendPlaintext(std::span<const std::uint8_t> data) {
        std::size_t off = 0;
        std::vector<std::uint8_t> scratch;
        while (off < data.size()) {
            const std::size_t chunk = std::min<std::size_t>(data.size() - off, sizes.cbMaximumMessage);
            scratch.resize(sizes.cbHeader + chunk + sizes.cbTrailer);
            std::memcpy(scratch.data() + sizes.cbHeader, data.data() + off, chunk);

            SecBuffer bufs[4]{};
            bufs[0].BufferType = SECBUFFER_STREAM_HEADER;
            bufs[0].cbBuffer = sizes.cbHeader;
            bufs[0].pvBuffer = scratch.data();
            bufs[1].BufferType = SECBUFFER_DATA;
            bufs[1].cbBuffer = static_cast<unsigned long>(chunk);
            bufs[1].pvBuffer = scratch.data() + sizes.cbHeader;
            bufs[2].BufferType = SECBUFFER_STREAM_TRAILER;
            bufs[2].cbBuffer = sizes.cbTrailer;
            bufs[2].pvBuffer = scratch.data() + sizes.cbHeader + chunk;
            bufs[3].BufferType = SECBUFFER_EMPTY;

            SecBufferDesc desc{SECBUFFER_VERSION, 4, bufs};
            const SECURITY_STATUS st = ::EncryptMessage(&ctx, 0, &desc, 0);
            if (st != SEC_E_OK) {
                return MakeError(ErrorCode::IoError, "Schannel EncryptMessage failed", static_cast<long>(st));
            }
            const std::size_t totalOut = bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
            ORBIT_TRY(transport->SendAll({std::span<const std::uint8_t>(scratch.data(), totalOut)}));
            off += chunk;
        }
        return Ok();
    }
};

TlsChannel::~TlsChannel() = default;

namespace {
std::string SecureProtocolName(CtxtHandle& ctx) {
    SecPkgContext_ConnectionInfo ci{};
    if (::QueryContextAttributesW(&ctx, SECPKG_ATTR_CONNECTION_INFO, &ci) != SEC_E_OK) return {};
    if (ci.dwProtocol & (SP_PROT_TLS1_3_SERVER | SP_PROT_TLS1_3_CLIENT)) return "TLS 1.3";
    if (ci.dwProtocol & (SP_PROT_TLS1_2_SERVER | SP_PROT_TLS1_2_CLIENT)) return "TLS 1.2";
    return {};
}
}  // namespace

Result<std::unique_ptr<TlsChannel>> TlsChannel::Accept(std::unique_ptr<net::ByteStream> transport,
                                                       const TlsIdentity& identity, std::uint32_t timeoutMs, std::stop_token stop) {
    if (!transport || !identity.CertContext()) {
        return MakeError(ErrorCode::InvalidArgument, "missing transport or TLS identity");
    }
    std::unique_ptr<TlsChannel> ch(new TlsChannel());
    ch->impl_ = std::make_unique<Impl>();
    ch->impl_->transport = std::move(transport);
    std::stop_callback cancel(stop, [socket = ch->impl_->transport.get()] { socket->Shutdown(); });

    PCCERT_CONTEXT cert = identity.CertContext();
    SCHANNEL_CRED credData{};
    credData.dwVersion = SCHANNEL_CRED_VERSION;
    credData.cCreds = 1;
    credData.paCred = &cert;
    credData.dwFlags = SCH_CRED_NO_SYSTEM_MAPPER | SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_MANUAL_CRED_VALIDATION |
                       SCH_CRED_MEMORY_STORE_CERT | SCH_CRED_DISABLE_RECONNECTS | SCH_USE_STRONG_CRYPTO;

    TimeStamp expiry{};
    SECURITY_STATUS st = ::AcquireCredentialsHandleW(nullptr, const_cast<LPWSTR>(UNISP_NAME_W), SECPKG_CRED_INBOUND,
                                                   nullptr, &credData, nullptr, nullptr, &ch->impl_->cred, &expiry);
    if (st != SEC_E_OK) {
        return MakeError(ErrorCode::Internal, "AcquireCredentialsHandleW(inbound) failed", static_cast<long>(st));
    }
    ch->impl_->hasCred = true;

    const std::int64_t deadline = NowUs() + static_cast<std::int64_t>(timeoutMs) * 1000;
    DWORD ctxAttr = 0;
    std::vector<std::uint8_t> tmp(16 * 1024);

    while (true) {
        if (ch->impl_->cipherBuf.empty()) {
            const std::int64_t remUs = deadline - NowUs();
            if (remUs <= 0) return MakeError(ErrorCode::Timeout, "TLS server handshake timed out");
            auto got = ch->impl_->transport->Receive(tmp, static_cast<std::uint32_t>((remUs + 999) / 1000));
            if (!got) return std::unexpected(got.error());
            ch->impl_->cipherBuf.insert(ch->impl_->cipherBuf.end(), tmp.begin(), tmp.begin() + *got);
        }

        SecBuffer inBufs[2]{};
        inBufs[0].BufferType = SECBUFFER_TOKEN;
        inBufs[0].cbBuffer = static_cast<unsigned long>(ch->impl_->cipherBuf.size());
        inBufs[0].pvBuffer = ch->impl_->cipherBuf.data();
        inBufs[1].BufferType = SECBUFFER_EMPTY;
        SecBufferDesc inDesc{SECBUFFER_VERSION, 2, inBufs};

        SecBuffer outBufs[1]{};
        outBufs[0].BufferType = SECBUFFER_TOKEN;
        SecBufferDesc outDesc{SECBUFFER_VERSION, 1, outBufs};

        const DWORD reqFlags = ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT | ASC_REQ_CONFIDENTIALITY |
                               ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM;
        st = ::AcceptSecurityContext(&ch->impl_->cred, ch->impl_->hasCtx ? &ch->impl_->ctx : nullptr, &inDesc,
                                     reqFlags, 0, &ch->impl_->ctx, &outDesc, &ctxAttr, &expiry);
        if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) ch->impl_->hasCtx = true;

        if (outBufs[0].cbBuffer > 0 && outBufs[0].pvBuffer) {
            const auto sendSt = ch->impl_->transport->SendAll(
                {std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(outBufs[0].pvBuffer), outBufs[0].cbBuffer)});
            ::FreeContextBuffer(outBufs[0].pvBuffer);
            if (!sendSt) return std::unexpected(sendSt.error());
        }

        if (st == SEC_E_INCOMPLETE_MESSAGE) {
            const std::int64_t remUs = deadline - NowUs();
            if (remUs <= 0) return MakeError(ErrorCode::Timeout, "TLS server handshake timed out (incomplete)");
            auto got = ch->impl_->transport->Receive(tmp, static_cast<std::uint32_t>((remUs + 999) / 1000));
            if (!got) return std::unexpected(got.error());
            ch->impl_->cipherBuf.insert(ch->impl_->cipherBuf.end(), tmp.begin(), tmp.begin() + *got);
            continue;
        }

        if (inBufs[1].BufferType == SECBUFFER_EXTRA && inBufs[1].cbBuffer > 0) {
            const std::size_t extra = inBufs[1].cbBuffer;
            const std::size_t consumed = ch->impl_->cipherBuf.size() - extra;
            ch->impl_->cipherBuf.erase(ch->impl_->cipherBuf.begin(),
                                       ch->impl_->cipherBuf.begin() + static_cast<std::ptrdiff_t>(consumed));
        } else if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) {
            ch->impl_->cipherBuf.clear();
        }

        if (st == SEC_E_OK) break;
        if (st == SEC_I_CONTINUE_NEEDED) continue;
        return MakeError(ErrorCode::AuthFailed, "TLS AcceptSecurityContext failed", static_cast<long>(st));
    }

    st = ::QueryContextAttributesW(&ch->impl_->ctx, SECPKG_ATTR_STREAM_SIZES, &ch->impl_->sizes);
    if (st != SEC_E_OK) {
        return MakeError(ErrorCode::Internal, "QueryContextAttributes(STREAM_SIZES) failed", static_cast<long>(st));
    }
    ch->protocolVersion_ = SecureProtocolName(ch->impl_->ctx);
    if (ch->protocolVersion_.empty()) return MakeError(ErrorCode::AuthFailed, "TLS 1.2 or newer required");
    ORBIT_LOG_DEBUG("tls", "server TLS handshake complete (proto={}, maxMsg={})", ch->protocolVersion_,
                    ch->impl_->sizes.cbMaximumMessage);
    return ch;
}

Result<std::unique_ptr<TlsChannel>> TlsChannel::Connect(
    std::unique_ptr<net::ByteStream> transport, std::optional<std::array<std::uint8_t, 32>> expectedFingerprint,
    std::uint32_t timeoutMs, std::stop_token stop) {
    if (!transport) return MakeError(ErrorCode::InvalidArgument, "missing transport");
    std::unique_ptr<TlsChannel> ch(new TlsChannel());
    ch->impl_ = std::make_unique<Impl>();
    ch->impl_->transport = std::move(transport);
    std::stop_callback cancel(stop, [socket = ch->impl_->transport.get()] { socket->Shutdown(); });

    SCHANNEL_CRED credData{};
    credData.dwVersion = SCHANNEL_CRED_VERSION;
    credData.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_NO_SERVERNAME_CHECK |
                       SCH_CRED_IGNORE_NO_REVOCATION_CHECK | SCH_CRED_IGNORE_REVOCATION_OFFLINE | SCH_USE_STRONG_CRYPTO;

    TimeStamp expiry{};
    SECURITY_STATUS st = ::AcquireCredentialsHandleW(nullptr, const_cast<LPWSTR>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND,
                                                   nullptr, &credData, nullptr, nullptr, &ch->impl_->cred, &expiry);
    if (st != SEC_E_OK) {
        return MakeError(ErrorCode::Internal, "AcquireCredentialsHandleW(outbound) failed", static_cast<long>(st));
    }
    ch->impl_->hasCred = true;

    const std::int64_t deadline = NowUs() + static_cast<std::int64_t>(timeoutMs) * 1000;
    DWORD ctxAttr = 0;
    std::vector<std::uint8_t> tmp(16 * 1024);
    const DWORD reqFlags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                           ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_MANUAL_CRED_VALIDATION |
                           ISC_REQ_USE_SUPPLIED_CREDS;

    // Initial ClientHello (no input buffers yet).
    {
        SecBuffer outBufs[1]{};
        outBufs[0].BufferType = SECBUFFER_TOKEN;
        SecBufferDesc outDesc{SECBUFFER_VERSION, 1, outBufs};
        st = ::InitializeSecurityContextW(&ch->impl_->cred, nullptr, nullptr, reqFlags, 0, 0, nullptr, 0,
                                          &ch->impl_->ctx, &outDesc, &ctxAttr, &expiry);
        if (st != SEC_I_CONTINUE_NEEDED && st != SEC_E_OK) {
            return MakeError(ErrorCode::AuthFailed, "TLS InitializeSecurityContext(initial) failed", static_cast<long>(st));
        }
        ch->impl_->hasCtx = true;
        if (outBufs[0].cbBuffer > 0 && outBufs[0].pvBuffer) {
            const auto sendSt = ch->impl_->transport->SendAll(
                {std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(outBufs[0].pvBuffer), outBufs[0].cbBuffer)});
            ::FreeContextBuffer(outBufs[0].pvBuffer);
            if (!sendSt) return std::unexpected(sendSt.error());
        }
    }

    while (st != SEC_E_OK) {
        if (ch->impl_->cipherBuf.empty() || st == SEC_E_INCOMPLETE_MESSAGE) {
            const std::int64_t remUs = deadline - NowUs();
            if (remUs <= 0) return MakeError(ErrorCode::Timeout, "TLS client handshake timed out");
            auto got = ch->impl_->transport->Receive(tmp, static_cast<std::uint32_t>((remUs + 999) / 1000));
            if (!got) return std::unexpected(got.error());
            ch->impl_->cipherBuf.insert(ch->impl_->cipherBuf.end(), tmp.begin(), tmp.begin() + *got);
        }

        SecBuffer inBufs[2]{};
        inBufs[0].BufferType = SECBUFFER_TOKEN;
        inBufs[0].cbBuffer = static_cast<unsigned long>(ch->impl_->cipherBuf.size());
        inBufs[0].pvBuffer = ch->impl_->cipherBuf.data();
        inBufs[1].BufferType = SECBUFFER_EMPTY;
        SecBufferDesc inDesc{SECBUFFER_VERSION, 2, inBufs};

        SecBuffer outBufs[1]{};
        outBufs[0].BufferType = SECBUFFER_TOKEN;
        SecBufferDesc outDesc{SECBUFFER_VERSION, 1, outBufs};

        st = ::InitializeSecurityContextW(&ch->impl_->cred, &ch->impl_->ctx, nullptr, reqFlags, 0, 0, &inDesc, 0,
                                          nullptr, &outDesc, &ctxAttr, &expiry);

        if (outBufs[0].cbBuffer > 0 && outBufs[0].pvBuffer) {
            const auto sendSt = ch->impl_->transport->SendAll(
                {std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(outBufs[0].pvBuffer), outBufs[0].cbBuffer)});
            ::FreeContextBuffer(outBufs[0].pvBuffer);
            if (!sendSt) return std::unexpected(sendSt.error());
        }

        if (st == SEC_E_INCOMPLETE_MESSAGE) continue;

        if (inBufs[1].BufferType == SECBUFFER_EXTRA && inBufs[1].cbBuffer > 0) {
            const std::size_t extra = inBufs[1].cbBuffer;
            const std::size_t consumed = ch->impl_->cipherBuf.size() - extra;
            ch->impl_->cipherBuf.erase(ch->impl_->cipherBuf.begin(),
                                       ch->impl_->cipherBuf.begin() + static_cast<std::ptrdiff_t>(consumed));
        } else if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) {
            ch->impl_->cipherBuf.clear();
        }

        if (st == SEC_E_OK) break;
        if (st == SEC_I_CONTINUE_NEEDED) continue;
        return MakeError(ErrorCode::AuthFailed, "TLS InitializeSecurityContext failed", static_cast<long>(st));
    }

    PCCERT_CONTEXT remoteCert = nullptr;
    st = ::QueryContextAttributesW(&ch->impl_->ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &remoteCert);
    if (st != SEC_E_OK || !remoteCert) {
        return MakeError(ErrorCode::AuthFailed, "server did not present a TLS certificate", static_cast<long>(st));
    }
    auto digest = Sha256(std::span<const std::uint8_t>(remoteCert->pbCertEncoded, remoteCert->cbCertEncoded));
    ::CertFreeCertificateContext(remoteCert);
    if (!digest) return std::unexpected(digest.error());
    ch->peerFingerprint_ = *digest;

    if (expectedFingerprint && !ConstantTimeEqual(*expectedFingerprint, ch->peerFingerprint_)) {
        return MakeError(ErrorCode::AuthFailed,
                         std::format("TLS certificate fingerprint mismatch (got {})", FormatFingerprintHex(ch->peerFingerprint_)));
    }

    st = ::QueryContextAttributesW(&ch->impl_->ctx, SECPKG_ATTR_STREAM_SIZES, &ch->impl_->sizes);
    if (st != SEC_E_OK) {
        return MakeError(ErrorCode::Internal, "QueryContextAttributes(STREAM_SIZES) failed", static_cast<long>(st));
    }
    ch->protocolVersion_ = SecureProtocolName(ch->impl_->ctx);
    if (ch->protocolVersion_.empty()) return MakeError(ErrorCode::AuthFailed, "TLS 1.2 or newer required");
    ORBIT_LOG_DEBUG("tls", "client TLS handshake complete (proto={}, peer sha256={})", ch->protocolVersion_,
                    FormatFingerprintHex(ch->peerFingerprint_));
    return ch;
}

Status TlsChannel::SendAll(std::initializer_list<std::span<const std::uint8_t>> parts) {
    std::lock_guard lock(impl_->sendMutex);
    std::size_t total = 0;
    for (const auto& p : parts) total += p.size();
    if (total == 0) return Ok();

    // Coalesce small scatter-gather parts into one TLS record when they fit in one chunk.
    if (total <= impl_->sizes.cbMaximumMessage && parts.size() > 1) {
        std::vector<std::uint8_t> combined;
        combined.reserve(total);
        for (const auto& p : parts) combined.insert(combined.end(), p.begin(), p.end());
        return impl_->SendPlaintext(combined);
    }
    for (const auto& p : parts) {
        if (!p.empty()) ORBIT_TRY(impl_->SendPlaintext(p));
    }
    return Ok();
}

Result<std::size_t> TlsChannel::Receive(std::span<std::uint8_t> buffer, std::uint32_t timeoutMs) {
    auto drainPlain = [&]() -> std::size_t {
        const std::size_t avail = impl_->plainBuf.size() - impl_->plainOffset;
        if (avail == 0) return 0;
        const std::size_t n = std::min(avail, buffer.size());
        std::memcpy(buffer.data(), impl_->plainBuf.data() + impl_->plainOffset, n);
        impl_->plainOffset += n;
        if (impl_->plainOffset == impl_->plainBuf.size()) {
            impl_->plainBuf.clear();
            impl_->plainOffset = 0;
        }
        return n;
    };

    if (const std::size_t n = drainPlain(); n > 0) return n;

    const std::int64_t deadline = NowUs() + static_cast<std::int64_t>(timeoutMs) * 1000;
    std::vector<std::uint8_t> tmp(32 * 1024);

    while (true) {
        if (!impl_->cipherBuf.empty()) {
            SecBuffer bufs[4]{};
            bufs[0].BufferType = SECBUFFER_DATA;
            bufs[0].cbBuffer = static_cast<unsigned long>(impl_->cipherBuf.size());
            bufs[0].pvBuffer = impl_->cipherBuf.data();
            bufs[1].BufferType = SECBUFFER_EMPTY;
            bufs[2].BufferType = SECBUFFER_EMPTY;
            bufs[3].BufferType = SECBUFFER_EMPTY;
            SecBufferDesc desc{SECBUFFER_VERSION, 4, bufs};

            const SECURITY_STATUS st = ::DecryptMessage(&impl_->ctx, &desc, 0, nullptr);
            if (st == SEC_E_OK) {
                for (int i = 0; i < 4; ++i) {
                    if (bufs[i].BufferType == SECBUFFER_DATA && bufs[i].cbBuffer > 0) {
                        const auto* p = static_cast<const std::uint8_t*>(bufs[i].pvBuffer);
                        impl_->plainBuf.insert(impl_->plainBuf.end(), p, p + bufs[i].cbBuffer);
                    }
                }
                std::size_t extraLen = 0;
                const std::uint8_t* extraPtr = nullptr;
                for (int i = 0; i < 4; ++i) {
                    if (bufs[i].BufferType == SECBUFFER_EXTRA && bufs[i].cbBuffer > 0) {
                        extraLen = bufs[i].cbBuffer;
                        extraPtr = static_cast<const std::uint8_t*>(bufs[i].pvBuffer);
                        break;
                    }
                }
                if (extraLen > 0 && extraPtr) {
                    std::memmove(impl_->cipherBuf.data(), extraPtr, extraLen);
                    impl_->cipherBuf.resize(extraLen);
                } else {
                    impl_->cipherBuf.clear();
                }
                if (const std::size_t n = drainPlain(); n > 0) return n;
                continue;  // zero-length TLS record; keep going
            }
            if (st == SEC_I_CONTEXT_EXPIRED) {
                return MakeError(ErrorCode::Closed, "TLS peer closed session cleanly");
            }
            if (st == SEC_E_INCOMPLETE_MESSAGE) {
                // Need more ciphertext from the socket.
            } else {
                return MakeError(ErrorCode::ProtocolError, "TLS DecryptMessage failed", static_cast<long>(st));
            }
        }

        const std::int64_t remUs = deadline - NowUs();
        if (remUs <= 0) return MakeError(ErrorCode::Timeout, "TLS receive timeout");
        auto got = impl_->transport->Receive(tmp, static_cast<std::uint32_t>((remUs + 999) / 1000));
        if (!got) return std::unexpected(got.error());
        impl_->cipherBuf.insert(impl_->cipherBuf.end(), tmp.begin(), tmp.begin() + *got);
    }
}

void TlsChannel::Shutdown() noexcept {
    if (impl_ && impl_->transport) impl_->transport->Shutdown();
}

}  // namespace orbit::security
