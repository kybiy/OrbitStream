#include "security/PairedDevices.h"

#include <algorithm>
#include <cstdlib>
#include <format>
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

std::string Sanitize(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '\r' || c == '\n') continue;
        out.push_back(c);
    }
    return out;
}

}  // namespace

Result<std::filesystem::path> PairedDevices::DefaultPath() {
    auto dir = platform::AppDataDirectory();
    if (!dir) return std::unexpected(dir.error());
    return *dir / L"paired_devices.conf";
}

Status PairedDevices::Load(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        std::lock_guard lock(mutex_);
        devices_.clear();
        return Ok();
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) return MakeError(ErrorCode::IoError, "cannot open paired devices file");
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string owned = ss.str();
    std::string_view text = owned;

    std::vector<PairedDevice> loaded;
    std::optional<PairedDevice> cur;
    auto flush = [&] {
        if (cur && !cur->id.empty()) loaded.push_back(std::move(*cur));
        cur.reset();
    };
    while (!text.empty()) {
        const auto nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        line = Trim(line);
        if (line.empty() || line.front() == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            flush();
            const auto sec = Trim(line.substr(1, line.size() - 2));
            if (sec.starts_with("device:")) {
                cur = PairedDevice{};
                cur->id = std::string(sec.substr(7));
            }
            continue;
        }
        if (!cur) continue;
        const auto eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const auto k = Trim(line.substr(0, eq));
        const auto v = Trim(line.substr(eq + 1));
        if (k == "label") cur->label = std::string(v);
        else if (k == "fingerprint") cur->fingerprintHex = std::string(v);
        else if (k == "revoked") cur->revoked = (v == "true" || v == "1");
        else if (k == "secret") cur->secretBlobB64 = std::string(v);
        else if (k == "created") cur->createdUnix = std::atoll(std::string(v).c_str());
        else if (k == "last_seen") cur->lastSeenUnix = std::atoll(std::string(v).c_str());
        else if (k == "expires") cur->expiresUnix = std::atoll(std::string(v).c_str());
    }
    flush();
    std::lock_guard lock(mutex_);
    devices_ = std::move(loaded);
    return Ok();
}

Status PairedDevices::Save(const std::filesystem::path& path) const {
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    std::vector<PairedDevice> copy;
    {
        std::lock_guard lock(mutex_);
        copy = devices_;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return MakeError(ErrorCode::IoError, "cannot write paired devices file");
    out << "# OrbitStream paired devices & revocation list\n";
    out << "# secrets are DPAPI-encrypted for this Windows account; edit labels/revoked only\n";
    for (const auto& d : copy) {
        out << "\n[device:" << Sanitize(d.id) << "]\n";
        out << "label = " << Sanitize(d.label) << "\n";
        if (!d.fingerprintHex.empty()) out << "fingerprint = " << Sanitize(d.fingerprintHex) << "\n";
        out << "revoked = " << (d.revoked ? "true" : "false") << "\n";
        if (!d.secretBlobB64.empty()) out << "secret = " << Sanitize(d.secretBlobB64) << "\n";  // DPAPI blob
        if (d.createdUnix) out << "created = " << d.createdUnix << "\n";
        if (d.lastSeenUnix) out << "last_seen = " << d.lastSeenUnix << "\n";
        if (d.expiresUnix) out << "expires = " << d.expiresUnix << "\n";
    }
    return Ok();
}

void PairedDevices::RecordOrUpdate(std::string id, std::string label, std::string fingerprintHex) {
    std::lock_guard lock(mutex_);
    for (auto& d : devices_) {
        if (d.id == id) {
            d.label = std::move(label);
            if (!fingerprintHex.empty()) d.fingerprintHex = std::move(fingerprintHex);
            return;
        }
    }
    PairedDevice d;
    d.id = std::move(id);
    d.label = std::move(label);
    d.fingerprintHex = std::move(fingerprintHex);
    devices_.push_back(std::move(d));
}

bool PairedDevices::IsRevoked(std::string_view id) const {
    std::lock_guard lock(mutex_);
    for (const auto& d : devices_) {
        if (d.id == id) return d.revoked;
    }
    return false;
}

Status PairedDevices::SetRevoked(std::string_view id, bool revoked) {
    std::lock_guard lock(mutex_);
    for (auto& d : devices_) {
        if (d.id == id) {
            d.revoked = revoked;
            return Ok();
        }
    }
    return MakeError(ErrorCode::InvalidArgument, "device not found");
}

std::vector<PairedDevice> PairedDevices::List() const {
    std::lock_guard lock(mutex_);
    return devices_;
}

}  // namespace orbit::security

namespace orbit::security {

Result<IssuedDevice> PairedDevices::Issue(std::string label, std::string hostFingerprintHex, std::int64_t nowUnix) {
    IssuedDevice dev;
    ORBIT_TRY(RandomBytes(dev.id));
    ORBIT_TRY(RandomBytes(dev.secret));
    dev.expiresUnix = nowUnix + kIdleExpirySec;
    auto blob = ProtectForCurrentUser(dev.secret);
    if (!blob) return std::unexpected(blob.error());
    PairedDevice d;
    d.id = HexLower(dev.id);
    d.label = std::move(label);
    d.fingerprintHex = std::move(hostFingerprintHex);
    d.secretBlobB64 = Base64Encode(*blob);
    d.createdUnix = d.lastSeenUnix = nowUnix;
    d.expiresUnix = dev.expiresUnix;
    std::lock_guard lock(mutex_);
    devices_.push_back(std::move(d));
    return dev;
}

std::optional<Bytes32> PairedDevices::ActiveSecret(const DeviceId& id, std::int64_t nowUnix) const {
    const std::string hex = HexLower(id);
    std::string blobB64;
    {
        std::lock_guard lock(mutex_);
        for (const auto& d : devices_) {
            if (d.id != hex) continue;
            if (d.revoked || d.secretBlobB64.empty() || (d.expiresUnix != 0 && nowUnix > d.expiresUnix)) return std::nullopt;
            blobB64 = d.secretBlobB64;
            break;
        }
    }
    if (blobB64.empty()) return std::nullopt;
    auto blob = Base64Decode(blobB64);
    if (!blob) return std::nullopt;
    auto plain = UnprotectForCurrentUser(*blob);
    if (!plain || plain->size() != 32) return std::nullopt;
    Bytes32 s{};
    std::copy(plain->begin(), plain->end(), s.begin());
    SecureZero(plain->data(), plain->size());
    return s;
}

void PairedDevices::Touch(const DeviceId& id, std::int64_t nowUnix) {
    const std::string hex = HexLower(id);
    std::lock_guard lock(mutex_);
    for (auto& d : devices_) {
        if (d.id == hex) {
            d.lastSeenUnix = nowUnix;
            d.expiresUnix = nowUnix + kIdleExpirySec;
        }
    }
}

Status PairedDevices::Rename(std::string_view id, std::string label) {
    std::lock_guard lock(mutex_);
    for (auto& d : devices_) {
        if (d.id == id) {
            d.label = std::move(label);
            return Ok();
        }
    }
    return MakeError(ErrorCode::InvalidArgument, "device not found");
}

Status PairedDevices::Remove(std::string_view id) {
    std::lock_guard lock(mutex_);
    const auto n = std::erase_if(devices_, [&](const PairedDevice& d) { return d.id == id; });
    return n ? Ok() : MakeError(ErrorCode::InvalidArgument, "device not found");
}

std::size_t PairedDevices::Size() const {
    std::lock_guard lock(mutex_);
    return devices_.size();
}

}  // namespace orbit::security
