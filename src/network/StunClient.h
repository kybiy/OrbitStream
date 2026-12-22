#pragma once
// R8.0: minimal RFC 5389 STUN client (Binding only), IPv4. No external dependencies (Winsock2 + CNG random).
// Used to learn the public mapping of the SAME UDP socket that later carries the hole punch and the media.
#include <winsock2.h>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/Result.h"

namespace orbit::net {

struct Ipv4Endpoint {
    std::uint32_t ip = 0;    // host byte order (a.b.c.d -> a<<24 | ...)
    std::uint16_t port = 0;  // host byte order
    [[nodiscard]] bool Valid() const noexcept { return ip != 0 && port != 0; }
    [[nodiscard]] bool operator==(const Ipv4Endpoint&) const noexcept = default;
    [[nodiscard]] std::string ToString() const;
    [[nodiscard]] sockaddr_in ToSockaddr() const noexcept;
    [[nodiscard]] static Ipv4Endpoint FromSockaddr(const sockaddr_in& a) noexcept;
    [[nodiscard]] static std::optional<Ipv4Endpoint> Parse(std::string_view text);  // "a.b.c.d:port"
};

inline constexpr std::uint32_t kStunMagicCookie = 0x2112A442u;
using StunTxId = std::array<std::uint8_t, 12>;

// 20-byte Binding Request (no attributes).
[[nodiscard]] std::vector<std::uint8_t> BuildStunBindingRequest(const StunTxId& tx);
// Encodes a Binding Success Response with XOR-MAPPED-ADDRESS (used by tests' mock server; also documents the format).
[[nodiscard]] std::vector<std::uint8_t> BuildStunBindingResponse(const StunTxId& tx, Ipv4Endpoint mapped, bool xorMapped = true);
// Strict parse: header, length, cookie, matching transaction id, attribute bounds; XOR-MAPPED-ADDRESS preferred,
// MAPPED-ADDRESS accepted as fallback. IPv4 family only.
[[nodiscard]] Result<Ipv4Endpoint> ParseStunBindingResponse(std::span<const std::uint8_t> msg, const StunTxId& expectedTx);

enum class NatMapping : std::uint8_t { Unknown = 0, EndpointIndependent = 1, EndpointDependent = 2 };
[[nodiscard]] std::string_view ToString(NatMapping m) noexcept;
// Same mapped ip:port from 2+ servers -> EndpointIndependent (cone); differing -> EndpointDependent (symmetric).
[[nodiscard]] NatMapping ClassifyNatMapping(std::span<const Ipv4Endpoint> mapped) noexcept;

struct StunServer {
    std::string host;  // name or dotted IPv4
    std::uint16_t port = 3478;
};
[[nodiscard]] std::vector<StunServer> DefaultStunServers();  // stun.l.google.com:19302, stun.cloudflare.com:3478

struct NatProbeResult {
    std::vector<Ipv4Endpoint> mapped;  // one per server that answered
    Ipv4Endpoint publicEndpoint;       // first mapping (the hole-punch candidate)
    NatMapping mapping = NatMapping::Unknown;
    std::string error;
};
// Queries every server over `udpSocket` (already bound; left bound and unchanged), 2 attempts each, total bound
// timeoutMs. Never closes the socket. Non-STUN datagrams arriving meanwhile are ignored.
[[nodiscard]] NatProbeResult ProbeNatOverSocket(SOCKET udpSocket, std::span<const StunServer> servers, int timeoutMs);

// Non-loopback, up IPv4 unicast addresses of this PC (LAN fast-path candidates; port = the socket's local port).
[[nodiscard]] std::vector<std::uint32_t> LocalIpv4Addresses();

}  // namespace orbit::net
