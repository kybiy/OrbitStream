#pragma once

// Pairing invitation shown by the host and pasted into the client:
//     orbit://192.168.1.20:47900/pair?fp=<64 hex SHA-256 of the host certificate>
// It carries everything the client needs to connect and to pin the host identity. It contains
// NO secret: authentication still needs the short-lived pairing code (first time) or the
// device credential issued afterwards.

#include <charconv>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>

namespace orbit::security {

struct Invitation {
    std::string address;
    std::uint16_t port = 0;
    std::string fingerprintHex;  // 64 uppercase hex
};

[[nodiscard]] inline std::string FormatInvitation(const Invitation& inv) {
    return std::format("orbit://{}:{}/pair?fp={}", inv.address, inv.port, inv.fingerprintHex);
}

enum class InvitationProblem : std::uint8_t { None, NotAnInvitation, MissingPort, BadAddress, BadPort, MissingFingerprint, BadFingerprint };

struct InvitationCheck {
    InvitationProblem problem = InvitationProblem::NotAnInvitation;
    Invitation invitation;  // valid only with InvitationProblem::None
};

// Same rules as ParseInvitation, but says what is wrong (for the client's form).
[[nodiscard]] inline InvitationCheck CheckInvitation(std::string_view text) {
    InvitationCheck r;
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    constexpr std::string_view kScheme = "orbit://";
    if (text.size() < kScheme.size()) return r;
    for (std::size_t i = 0; i < kScheme.size(); ++i) {
        const char c = text[i] >= 'A' && text[i] <= 'Z' ? static_cast<char>(text[i] + 32) : text[i];
        if (c != kScheme[i]) return r;
    }
    text.remove_prefix(kScheme.size());
    const auto slash = text.find('/');
    const std::string_view hostPort = text.substr(0, slash);
    const std::string_view rest = slash == std::string_view::npos ? std::string_view{} : text.substr(slash);
    const auto colon = hostPort.rfind(':');
    if (colon == std::string_view::npos) {
        r.problem = hostPort.empty() ? InvitationProblem::BadAddress : InvitationProblem::MissingPort;
        return r;
    }
    Invitation inv;
    inv.address = std::string(hostPort.substr(0, colon));
    if (inv.address.empty()) {
        r.problem = InvitationProblem::BadAddress;
        return r;
    }
    for (const char c : inv.address) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-';
        if (!ok) {  // IPv4 / hostname only; no user-info, no injection
            r.problem = InvitationProblem::BadAddress;
            return r;
        }
    }
    const auto portText = hostPort.substr(colon + 1);
    unsigned port = 0;
    const auto [p, ec] = std::from_chars(portText.data(), portText.data() + portText.size(), port);
    if (portText.empty() || ec != std::errc{} || p != portText.data() + portText.size() || port < 1024 || port > 65535) {
        r.problem = InvitationProblem::BadPort;
        return r;
    }
    inv.port = static_cast<std::uint16_t>(port);
    constexpr std::string_view kPath = "/pair?fp=";
    if (!rest.starts_with(kPath)) {
        r.problem = InvitationProblem::MissingFingerprint;
        return r;
    }
    const std::string_view fp = rest.substr(kPath.size());
    if (fp.size() != 64) {
        r.problem = fp.empty() ? InvitationProblem::MissingFingerprint : InvitationProblem::BadFingerprint;
        return r;
    }
    for (const char c : fp) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) {
            r.problem = InvitationProblem::BadFingerprint;
            return r;
        }
        inv.fingerprintHex.push_back(c >= 'a' && c <= 'f' ? static_cast<char>(c - 32) : c);
    }
    r.problem = InvitationProblem::None;
    r.invitation = std::move(inv);
    return r;
}

[[nodiscard]] inline std::optional<Invitation> ParseInvitation(std::string_view text) {
    auto r = CheckInvitation(text);
    if (r.problem != InvitationProblem::None) return std::nullopt;
    return std::move(r.invitation);
}

}  // namespace orbit::security
