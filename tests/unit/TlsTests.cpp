#include <gtest/gtest.h>

#include <windows.h>
#include <ncrypt.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <thread>

#include "host/StreamServer.h"
#include "network/Handshake.h"
#include "network/Socket.h"
#include "security/PairedDevices.h"
#include "security/SecretStore.h"
#include "security/Tls.h"

using namespace orbit;
using namespace orbit::security;

namespace {

std::uint16_t NextTlsPort() {
    static std::atomic<std::uint16_t> port{48500};
    return port++;
}

}  // namespace

TEST(TlsTransport, SelfSignedTlsHandshakeAndPinnedFingerprintRoundTrip) {
    net::WinsockScope wsa;
    auto identity = TlsIdentity::CreateSelfSigned(L"OrbitStream Test Host");
    ASSERT_TRUE(identity.has_value()) << identity.error().Describe();
    const std::string fpHex = (*identity)->FingerprintHex();
    EXPECT_EQ(fpHex.size(), 64u);
    auto parsedFp = ParseFingerprintHex(fpHex);
    ASSERT_TRUE(parsedFp.has_value());

    HostConfig cfg;
    cfg.port = NextTlsPort();
    cfg.requireConsentPrompt = false;
    cfg.useTls = true;
    auto code = *SessionCode::Generate();

    host::StreamServerCallbacks cb;
    host::StreamServer server(cfg, code, cb);
    server.SetTlsIdentity(*identity);
    server.SetStreamConfig(net::StreamConfigMsg{1, 1280, 720, 60, 20000, 1280, 720});
    ASSERT_TRUE(server.Start().has_value());

    // Valid pinned fingerprint succeeds over real Schannel TLS.
    {
        auto raw = net::TcpSocket::ConnectLoopback("127.0.0.1", cfg.port, 2000);
        ASSERT_TRUE(raw.has_value());
        auto tls = TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)), *parsedFp, 5000);
        ASSERT_TRUE(tls.has_value()) << tls.error().Describe();
        net::MessageChannel ch(std::move(*tls));
        auto sc = net::RunClientHandshake(ch, code, "tls-client", 2000, 2000);
        ASSERT_TRUE(sc.has_value()) << sc.error().Describe();
        EXPECT_EQ(sc->width, 1280u);
        (void)ch.Send(net::MessageType::Disconnect, net::EncodeU8(5));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // Wrong fingerprint is rejected before any application message is sent.
    {
        auto badFp = *parsedFp;
        badFp[0] ^= 0xFF;
        auto raw = net::TcpSocket::ConnectLoopback("127.0.0.1", cfg.port, 2000);
        ASSERT_TRUE(raw.has_value());
        auto tls = TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)), badFp, 5000);
        ASSERT_FALSE(tls.has_value());
        EXPECT_EQ(tls.error().code, ErrorCode::AuthFailed);
    }

    server.Stop();
}

TEST(TlsTransport, UnencryptedLanIsRejectedAndDeviceRevocationBlocksReconnect) {
    HostConfig badHost;
    badHost.bindAddress = "0.0.0.0";
    badHost.allowLan = true;
    badHost.useTls = false;
    EXPECT_EQ(badHost.Validate().error().code, ErrorCode::PermissionDenied);

    ClientConfig badClient;
    badClient.hostAddress = "192.168.1.50";
    badClient.useTls = true;
    badClient.expectedCertFingerprint = "";
    EXPECT_EQ(badClient.Validate().error().code, ErrorCode::PermissionDenied);

    badClient.expectedCertFingerprint = std::string(64, 'A');
    EXPECT_TRUE(badClient.Validate().has_value());

    // Device credentials: issued over TLS after code pairing, used without the code, revocable by id.
    net::WinsockScope wsa;
    auto devices = std::make_shared<PairedDevices>();

    HostConfig cfg;
    cfg.port = NextTlsPort();
    cfg.requireConsentPrompt = false;
    cfg.useTls = true;
    auto code = *SessionCode::Generate();
    auto idRes = TlsIdentity::CreateSelfSigned();
    ASSERT_TRUE(idRes.has_value()) << idRes.error().Describe();
    auto identity = *idRes;

    host::StreamServer server(cfg, code, {});
    server.SetTlsIdentity(identity);
    server.SetPairedDevices(devices);
    server.SetStreamConfig(net::StreamConfigMsg{1, 1280, 720, 30, 6000, 1280, 720});
    ASSERT_TRUE(server.Start().has_value());

    auto connect = [&](const net::ClientCredential* cred, const SessionCode* withCode) {
        auto raw = net::TcpSocket::ConnectLoopback("127.0.0.1", cfg.port, 2000);
        EXPECT_TRUE(raw.has_value());
        auto tls = TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)), identity->FingerprintBytes(), 5000);
        EXPECT_TRUE(tls.has_value());
        auto ch = std::make_unique<net::MessageChannel>(std::move(*tls));
        auto r = net::RunClientHandshakeV2(*ch, withCode, cred, "test-pc", 2000, 2000);
        (void)ch->Send(net::MessageType::Disconnect, net::EncodeU8(5));
        ch->Shutdown();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        return r;
    };
    auto first = connect(nullptr, &code);
    ASSERT_TRUE(first.has_value()) << first.error().Describe();
    ASSERT_TRUE(first->grant.has_value()) << "TLS code pairing must issue a device credential";
    EXPECT_EQ(devices->Size(), 1u);
    net::ClientCredential cred{first->grant->deviceId, first->grant->secret};
    auto again = connect(&cred, nullptr);  // no pairing code needed any more
    ASSERT_TRUE(again.has_value()) << again.error().Describe();
    EXPECT_TRUE(again->usedDeviceCredential);
    EXPECT_FALSE(again->grant.has_value());

    net::ClientCredential forged = cred;
    forged.secret[0] ^= 1;
    auto bad = connect(&forged, nullptr);
    ASSERT_FALSE(bad.has_value());

    ASSERT_TRUE(devices->SetRevoked(HexLower(cred.deviceId), true).has_value());
    auto revoked = connect(&cred, nullptr);
    ASSERT_FALSE(revoked.has_value());
    EXPECT_EQ(revoked.error().code, ErrorCode::NotFound);
    server.Stop();
}

TEST(TlsTransport, IdentityUsesSoftwareCngSilentlyWithoutSmartCardOrPersonalStore) {
    auto idRes = TlsIdentity::CreateSelfSigned(L"OrbitStream Silent CNG Check");
    ASSERT_TRUE(idRes.has_value()) << idRes.error().Describe();
    auto id = *idRes;
    EXPECT_EQ(id->FingerprintHex().size(), 64u);

    PCCERT_CONTEXT cert = id->CertContext();
    ASSERT_NE(cert, nullptr);

    CERT_KEY_CONTEXT keyCtx{};
    DWORD keyCtxSize = sizeof(keyCtx);
    ASSERT_TRUE(::CertGetCertificateContextProperty(cert, CERT_KEY_CONTEXT_PROP_ID, &keyCtx, &keyCtxSize));
    EXPECT_EQ(keyCtx.dwKeySpec, CERT_NCRYPT_KEY_SPEC);
    ASSERT_NE(keyCtx.hNCryptKey, 0u);

    NCRYPT_PROV_HANDLE prov = 0;
    DWORD outBytes = 0;
    ASSERT_EQ(::NCryptGetProperty(keyCtx.hNCryptKey, NCRYPT_PROVIDER_HANDLE_PROPERTY, reinterpret_cast<PBYTE>(&prov),
                                  sizeof(prov), &outBytes, 0),
              ERROR_SUCCESS);
    ASSERT_NE(prov, 0u);

    DWORD nameBytes = 0;
    ASSERT_EQ(::NCryptGetProperty(prov, NCRYPT_NAME_PROPERTY, nullptr, 0, &nameBytes, 0), ERROR_SUCCESS);
    ASSERT_GE(nameBytes, sizeof(wchar_t));
    std::wstring provName(nameBytes / sizeof(wchar_t), L'\0');
    ASSERT_EQ(::NCryptGetProperty(prov, NCRYPT_NAME_PROPERTY, reinterpret_cast<PBYTE>(provName.data()), nameBytes,
                                  &nameBytes, 0),
              ERROR_SUCCESS);
    while (!provName.empty() && provName.back() == L'\0') provName.pop_back();
    EXPECT_EQ(provName, std::wstring(MS_KEY_STORAGE_PROVIDER));
    (void)::NCryptFreeObject(prov);

    DWORD provInfoBytes = 0;
    if (::CertGetCertificateContextProperty(cert, CERT_KEY_PROV_INFO_PROP_ID, nullptr, &provInfoBytes) &&
        provInfoBytes >= sizeof(CRYPT_KEY_PROV_INFO)) {
        std::vector<std::uint8_t> buf(provInfoBytes);
        ASSERT_TRUE(::CertGetCertificateContextProperty(cert, CERT_KEY_PROV_INFO_PROP_ID, buf.data(), &provInfoBytes));
        const auto* info = reinterpret_cast<const CRYPT_KEY_PROV_INFO*>(buf.data());
        ASSERT_NE(info->pwszProvName, nullptr);
        EXPECT_EQ(std::wstring(info->pwszProvName), std::wstring(MS_KEY_STORAGE_PROVIDER));
        EXPECT_NE(info->dwFlags & CRYPT_SILENT, 0u);
    }
}

TEST(TlsTransport, PersistentHostIdentityKeepsFingerprintAcrossRestarts) {
    const auto dir = std::filesystem::temp_directory_path() / "orbit_r3_identity_test";
    std::filesystem::create_directories(dir);
    const auto cert = dir / "host_identity.cer";
    constexpr std::wstring_view kTestKey = L"OrbitStream-Test-Identity-R3";
    (void)TlsIdentity::DeletePersistent(cert, kTestKey);  // clean slate (test key only)

    auto a = TlsIdentity::LoadOrCreatePersistent(cert, kTestKey);
    ASSERT_TRUE(a.has_value()) << a.error().Describe();
    const auto fp = (*a)->FingerprintHex();
    a->reset();
    auto b = TlsIdentity::LoadOrCreatePersistent(cert, kTestKey);
    ASSERT_TRUE(b.has_value()) << b.error().Describe();
    EXPECT_EQ((*b)->FingerprintHex(), fp) << "fingerprint must be stable so clients can pin it";

    // Regression (found live): a RELOADED identity must still work for a real Schannel server
    // handshake (lsass needs CERT_KEY_PROV_INFO on the certificate re-read from disk).
    {
        net::WinsockScope wsa;
        HostConfig cfg;
        cfg.port = NextTlsPort();
        cfg.requireConsentPrompt = false;
        cfg.useTls = true;
        auto code = *SessionCode::Generate();
        host::StreamServer server(cfg, code, {});
        server.SetTlsIdentity(*b);
        server.SetStreamConfig(net::StreamConfigMsg{1, 1280, 720, 30, 6000, 1280, 720});
        ASSERT_TRUE(server.Start().has_value());
        auto raw = net::TcpSocket::ConnectLoopback("127.0.0.1", cfg.port, 2000);
        ASSERT_TRUE(raw.has_value());
        auto tls = TlsChannel::Connect(std::make_unique<net::TcpSocket>(std::move(*raw)), (*b)->FingerprintBytes(), 5000);
        ASSERT_TRUE(tls.has_value()) << tls.error().Describe();
        net::MessageChannel ch(std::move(*tls));
        EXPECT_TRUE(net::RunClientHandshake(ch, code, "reload-test", 2000, 2000).has_value());
        ch.Shutdown();
        server.Stop();
    }

    b->reset();
    ASSERT_TRUE(TlsIdentity::DeletePersistent(cert, kTestKey).has_value());
    auto c = TlsIdentity::LoadOrCreatePersistent(cert, kTestKey);
    ASSERT_TRUE(c.has_value());
    EXPECT_NE((*c)->FingerprintHex(), fp) << "a reset identity must be visibly different";
    c->reset();
    (void)TlsIdentity::DeletePersistent(cert, kTestKey);
    std::filesystem::remove_all(dir);
}

TEST(PairedDevicesR3, SecretsAreDpapiProtectedExpireAndSurviveReload) {
    PairedDevices d;
    const std::int64_t now = 1'800'000'000;
    auto dev = d.Issue("Living-room PC", std::string(64, 'A'), now);
    ASSERT_TRUE(dev.has_value()) << dev.error().Describe();
    auto s = d.ActiveSecret(dev->id, now + 10);
    ASSERT_TRUE(s.has_value());
    EXPECT_EQ(*s, dev->secret);
    EXPECT_FALSE(d.ActiveSecret(dev->id, now + PairedDevices::kIdleExpirySec + 1).has_value()) << "idle device expires";
    d.Touch(dev->id, now + PairedDevices::kIdleExpirySec - 10);
    EXPECT_TRUE(d.ActiveSecret(dev->id, now + PairedDevices::kIdleExpirySec + 1).has_value()) << "sliding expiry";

    const auto file = std::filesystem::temp_directory_path() / "orbit_r3_paired_test.conf";
    ASSERT_TRUE(d.Save(file).has_value());
    std::ifstream in(file);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    EXPECT_EQ(text.find(HexLower(dev->secret)), std::string::npos) << "secret must not be stored in plaintext";
    EXPECT_EQ(text.find(Base64Encode(dev->secret)), std::string::npos);
    PairedDevices loaded;
    ASSERT_TRUE(loaded.Load(file).has_value());
    EXPECT_TRUE(loaded.ActiveSecret(dev->id, now + 20).has_value());
    ASSERT_TRUE(loaded.SetRevoked(HexLower(dev->id), true).has_value());
    EXPECT_FALSE(loaded.ActiveSecret(dev->id, now + 20).has_value());
    std::filesystem::remove(file);
}
