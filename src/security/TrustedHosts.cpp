#include "security/TrustedHosts.h"

#include <charconv>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "platform/Win32.h"

namespace orbit::security {
namespace {

std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

std::string Clean(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c != '\r' && c != '\n' && c != '[' && c != ']') out.push_back(c);
    }
    return out;
}

}  // namespace

Result<std::filesystem::path> TrustedHosts::DefaultPath() {
    auto dir = platform::AppDataDirectory();
    if (!dir) return std::unexpected(dir.error());
    return *dir / L"trusted_hosts.conf";
}

Status TrustedHosts::Load(const std::filesystem::path& path) {
    hosts_.clear();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return Ok();
    std::ifstream in(path, std::ios::binary);
    if (!in) return MakeError(ErrorCode::IoError, "cannot open trusted hosts file");
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    std::string_view rest = text;
    std::optional<TrustedHost> cur;
    auto flush = [&] {
        if (cur && !cur->address.empty() && cur->port != 0 && cur->fingerprintHex.size() == 64) hosts_.push_back(*cur);
        cur.reset();
    };
    while (!rest.empty()) {
        const auto nl = rest.find('\n');
        std::string_view line = Trim(rest.substr(0, nl));
        rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
        if (line.empty() || line.front() == '#') continue;
        if (line == "[host]") {
            flush();
            cur = TrustedHost{};
            continue;
        }
        if (!cur) continue;
        const auto eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const auto k = Trim(line.substr(0, eq));
        const auto v = Trim(line.substr(eq + 1));
        if (k == "name") cur->name = std::string(v);
        else if (k == "address") cur->address = std::string(v);
        else if (k == "port") {
            unsigned p = 0;
            std::from_chars(v.data(), v.data() + v.size(), p);
            cur->port = p <= 65535 ? static_cast<std::uint16_t>(p) : 0;
        } else if (k == "fingerprint") cur->fingerprintHex = std::string(v);
        else if (k == "device_id") cur->deviceIdHex = std::string(v);
        else if (k == "device_secret") cur->secretBlobB64 = std::string(v);
        else if (k == "expires") cur->expiresUnix = std::atoll(std::string(v).c_str());
        else if (k == "connection_mode") cur->directP2p = v == "direct-p2p";
        else if (k == "rendezvous_url" && v.size() <= 200 && (v.starts_with("https://") || v.starts_with("http://"))) cur->rendezvousUrl = std::string(v);
        else if (k == "rendezvous_room" && v.size() <= 16) cur->rendezvousRoom = std::string(v);
    }
    flush();
    return Ok();
}

Status TrustedHosts::Save(const std::filesystem::path& path) const {
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    const auto tmp = std::filesystem::path(path).concat(L".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return MakeError(ErrorCode::IoError, "cannot write trusted hosts file");
        out << "# OrbitStream trusted hosts. Fingerprints are public; device_secret is DPAPI-encrypted\n"
               "# for this Windows account and useless elsewhere. Delete a [host] block to forget it.\n";
        for (const auto& h : hosts_) {
            out << "\n[host]\nname = " << Clean(h.name) << "\naddress = " << Clean(h.address) << "\nport = " << h.port
                << "\nfingerprint = " << Clean(h.fingerprintHex) << "\n";
            if (h.directP2p) {
                out << "connection_mode = direct-p2p\n";
                if (h.OneClickDirect()) out << "rendezvous_url = " << Clean(h.rendezvousUrl) << "\nrendezvous_room = " << Clean(h.rendezvousRoom) << "\n";
            }
            if (h.HasCredential()) {
                out << "device_id = " << Clean(h.deviceIdHex) << "\ndevice_secret = " << Clean(h.secretBlobB64)
                    << "\nexpires = " << h.expiresUnix << "\n";
            }
        }
        if (!out) return MakeError(ErrorCode::IoError, "cannot write trusted hosts file");
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) return MakeError(ErrorCode::IoError, "cannot replace trusted hosts file: " + ec.message());
    return Ok();
}

std::optional<TrustedHost> TrustedHosts::Find(std::string_view address, std::uint16_t port) const {
    for (const auto& h : hosts_) {
        if (h.address == address && h.port == port) return h;
    }
    return std::nullopt;
}

void TrustedHosts::Upsert(TrustedHost host) {
    if (host.name.empty()) host.name = host.address;
    for (auto& h : hosts_) {
        if (h.address == host.address && h.port == host.port) {
            h = std::move(host);
            return;
        }
    }
    hosts_.push_back(std::move(host));
}

void TrustedHosts::ForgetCredential(std::string_view address, std::uint16_t port) {
    for (auto& h : hosts_) {
        if (h.address == address && h.port == port) {
            h.deviceIdHex.clear();
            h.secretBlobB64.clear();
            h.expiresUnix = 0;
        }
    }
}

Status TrustedHosts::AttachCredential(TrustedHost& host, const DeviceId& id, const Bytes32& secret, std::int64_t expiresUnix) {
    auto blob = ProtectForCurrentUser(secret);
    if (!blob) return std::unexpected(blob.error());
    host.deviceIdHex = HexLower(id);
    host.secretBlobB64 = Base64Encode(*blob);
    host.expiresUnix = expiresUnix;
    return Ok();
}

std::optional<DeviceCredentialPlain> TrustedHosts::Credential(const TrustedHost& host, std::int64_t nowUnix) {
    if (!host.HasCredential() || (host.expiresUnix != 0 && nowUnix > host.expiresUnix)) return std::nullopt;
    auto id = HexDecode(host.deviceIdHex);
    auto blob = Base64Decode(host.secretBlobB64);
    if (!id || id->size() != 16 || !blob) return std::nullopt;
    auto plain = UnprotectForCurrentUser(*blob);
    if (!plain || plain->size() != 32) return std::nullopt;
    DeviceCredentialPlain c;
    std::copy(id->begin(), id->end(), c.deviceId.begin());
    std::copy(plain->begin(), plain->end(), c.secret.begin());
    SecureZero(plain->data(), plain->size());
    return c;
}

}  // namespace orbit::security

namespace orbit::security {

bool TrustedHosts::Remove(std::string_view address, std::uint16_t port) {
    const auto before = hosts_.size();
    std::erase_if(hosts_, [&](const TrustedHost& h) { return h.address == address && h.port == port; });
    return hosts_.size() != before;
}

}  // namespace orbit::security
