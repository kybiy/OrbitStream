#include "network/StunClient.h"

#include <iphlpapi.h>
#include <ws2tcpip.h>

#include <chrono>
#include <format>

#include "core/Clock.h"
#include "security/Crypto.h"

namespace orbit::net {
namespace {

constexpr std::uint16_t kBindingRequest = 0x0001;
constexpr std::uint16_t kBindingSuccess = 0x0101;
constexpr std::uint16_t kAttrMappedAddress = 0x0001;
constexpr std::uint16_t kAttrXorMappedAddress = 0x0020;

std::uint16_t Be16(const std::uint8_t* p) { return static_cast<std::uint16_t>((p[0] << 8) | p[1]); }
std::uint32_t Be32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) | (static_cast<std::uint32_t>(p[2]) << 8) | p[3];
}
void Put16(std::vector<std::uint8_t>& v, std::uint16_t x) {
    v.push_back(static_cast<std::uint8_t>(x >> 8));
    v.push_back(static_cast<std::uint8_t>(x));
}
void Put32(std::vector<std::uint8_t>& v, std::uint32_t x) {
    Put16(v, static_cast<std::uint16_t>(x >> 16));
    Put16(v, static_cast<std::uint16_t>(x));
}
void PutHeader(std::vector<std::uint8_t>& v, std::uint16_t type, std::uint16_t len, const StunTxId& tx) {
    Put16(v, type);
    Put16(v, len);
    Put32(v, kStunMagicCookie);
    v.insert(v.end(), tx.begin(), tx.end());
}

std::optional<std::uint32_t> Resolve(const std::string& host) {
    in_addr a{};
    if (::inet_pton(AF_INET, host.c_str(), &a) == 1) return ntohl(a.s_addr);
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return std::nullopt;
    const auto ip = ntohl(reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr.s_addr);
    ::freeaddrinfo(res);
    return ip;
}

}  // namespace

std::string Ipv4Endpoint::ToString() const {
    return std::format("{}.{}.{}.{}:{}", ip >> 24, (ip >> 16) & 0xFF, (ip >> 8) & 0xFF, ip & 0xFF, port);
}
sockaddr_in Ipv4Endpoint::ToSockaddr() const noexcept {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(ip);
    a.sin_port = htons(port);
    return a;
}
Ipv4Endpoint Ipv4Endpoint::FromSockaddr(const sockaddr_in& a) noexcept { return {ntohl(a.sin_addr.s_addr), ntohs(a.sin_port)}; }
std::optional<Ipv4Endpoint> Ipv4Endpoint::Parse(std::string_view text) {
    const auto colon = text.rfind(':');
    if (colon == std::string_view::npos) return std::nullopt;
    const std::string host(text.substr(0, colon));
    in_addr a{};
    if (::inet_pton(AF_INET, host.c_str(), &a) != 1) return std::nullopt;
    unsigned port = 0;
    for (char c : text.substr(colon + 1)) {
        if (c < '0' || c > '9') return std::nullopt;
        port = port * 10 + static_cast<unsigned>(c - '0');
        if (port > 65535) return std::nullopt;
    }
    if (port == 0) return std::nullopt;
    return Ipv4Endpoint{ntohl(a.s_addr), static_cast<std::uint16_t>(port)};
}

std::vector<std::uint8_t> BuildStunBindingRequest(const StunTxId& tx) {
    std::vector<std::uint8_t> v;
    v.reserve(20);
    PutHeader(v, kBindingRequest, 0, tx);
    return v;
}

std::vector<std::uint8_t> BuildStunBindingResponse(const StunTxId& tx, Ipv4Endpoint mapped, bool xorMapped) {
    std::vector<std::uint8_t> v;
    PutHeader(v, kBindingSuccess, 12, tx);
    Put16(v, xorMapped ? kAttrXorMappedAddress : kAttrMappedAddress);
    Put16(v, 8);
    v.push_back(0);
    v.push_back(0x01);  // IPv4
    Put16(v, xorMapped ? static_cast<std::uint16_t>(mapped.port ^ (kStunMagicCookie >> 16)) : mapped.port);
    Put32(v, xorMapped ? mapped.ip ^ kStunMagicCookie : mapped.ip);
    return v;
}

Result<Ipv4Endpoint> ParseStunBindingResponse(std::span<const std::uint8_t> m, const StunTxId& tx) {
    auto bad = [](std::string_view why) { return MakeError(ErrorCode::ProtocolError, std::format("STUN: {}", why)); };
    if (m.size() < 20) return bad("truncated header");
    if ((m[0] & 0xC0) != 0) return bad("not a STUN message");
    if (Be16(&m[0]) != kBindingSuccess) return bad("not a Binding success response");
    const std::size_t len = Be16(&m[2]);
    if (len % 4 != 0 || 20 + len != m.size()) return bad("length mismatch");
    if (Be32(&m[4]) != kStunMagicCookie) return bad("bad magic cookie");
    if (!std::equal(tx.begin(), tx.end(), m.begin() + 8)) return bad("transaction id mismatch");
    std::optional<Ipv4Endpoint> xorAddr, plain;
    std::size_t i = 20;
    while (i + 4 <= m.size()) {
        const std::uint16_t type = Be16(&m[i]), alen = Be16(&m[i + 2]);
        const std::size_t padded = (alen + 3u) & ~3u;
        if (i + 4 + padded > m.size()) return bad("attribute overruns message");
        const std::uint8_t* a = &m[i + 4];
        if ((type == kAttrXorMappedAddress || type == kAttrMappedAddress) && alen >= 8 && a[1] == 0x01) {
            Ipv4Endpoint e{Be32(a + 4), Be16(a + 2)};
            if (type == kAttrXorMappedAddress) {
                e.port = static_cast<std::uint16_t>(e.port ^ (kStunMagicCookie >> 16));
                e.ip ^= kStunMagicCookie;
                xorAddr = e;
            } else {
                plain = e;
            }
        }
        i += 4 + padded;
    }
    if (i != m.size()) return bad("trailing bytes");
    if (xorAddr && xorAddr->Valid()) return *xorAddr;
    if (plain && plain->Valid()) return *plain;
    return bad("no IPv4 mapped address");
}

std::string_view ToString(NatMapping m) noexcept {
    switch (m) {
        case NatMapping::EndpointIndependent: return "endpoint-independent (cone)";
        case NatMapping::EndpointDependent: return "endpoint-dependent (symmetric)";
        default: return "unknown";
    }
}

NatMapping ClassifyNatMapping(std::span<const Ipv4Endpoint> mapped) noexcept {
    if (mapped.size() < 2) return NatMapping::Unknown;
    for (const auto& e : mapped.subspan(1)) {
        if (!(e == mapped[0])) return NatMapping::EndpointDependent;
    }
    return NatMapping::EndpointIndependent;
}

std::vector<StunServer> DefaultStunServers() { return {{"stun.l.google.com", 19302}, {"stun.cloudflare.com", 3478}}; }

NatProbeResult ProbeNatOverSocket(SOCKET s, std::span<const StunServer> servers, int timeoutMs) {
    NatProbeResult r;
    struct Pending {
        sockaddr_in to{};
        StunTxId tx{};
        bool done = false;
    };
    std::vector<Pending> pend;
    for (const auto& sv : servers) {
        const auto ip = Resolve(sv.host);
        if (!ip) continue;
        Pending p;
        p.to = Ipv4Endpoint{*ip, sv.port}.ToSockaddr();
        if (!security::RandomBytes(p.tx)) continue;
        pend.push_back(p);
    }
    if (pend.empty()) {
        r.error = "no STUN server could be resolved";
        return r;
    }
    const std::int64_t deadline = NowUs() + static_cast<std::int64_t>(timeoutMs) * 1000;
    const std::int64_t resendEvery = std::max<std::int64_t>(static_cast<std::int64_t>(timeoutMs) * 1000 / 3, 50'000);
    std::int64_t nextSend = 0;
    std::uint8_t buf[1500];
    while (NowUs() < deadline) {
        const std::int64_t now = NowUs();
        bool allDone = true;
        for (auto& p : pend) allDone &= p.done;
        if (allDone) break;
        if (now >= nextSend) {
            for (auto& p : pend) {
                if (p.done) continue;
                const auto req = BuildStunBindingRequest(p.tx);
                (void)::sendto(s, reinterpret_cast<const char*>(req.data()), static_cast<int>(req.size()), 0,
                               reinterpret_cast<const sockaddr*>(&p.to), sizeof(p.to));
            }
            nextSend = now + resendEvery;
        }
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(s, &rd);
        const std::int64_t waitUs = std::max<std::int64_t>(1000, std::min(nextSend, deadline) - NowUs());
        timeval tv{static_cast<long>(waitUs / 1'000'000), static_cast<long>(waitUs % 1'000'000)};
        if (::select(0, &rd, nullptr, nullptr, &tv) <= 0) continue;
        sockaddr_in from{};
        int fl = sizeof(from);
        const int n = ::recvfrom(s, reinterpret_cast<char*>(buf), sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n <= 0) continue;
        for (auto& p : pend) {
            if (p.done || from.sin_addr.s_addr != p.to.sin_addr.s_addr || from.sin_port != p.to.sin_port) continue;
            if (auto e = ParseStunBindingResponse({buf, static_cast<std::size_t>(n)}, p.tx)) {
                p.done = true;
                r.mapped.push_back(*e);
            }
        }
    }
    if (r.mapped.empty()) {
        r.error = "no STUN response (UDP blocked?)";
        return r;
    }
    r.publicEndpoint = r.mapped.front();
    r.mapping = ClassifyNatMapping(r.mapped);
    return r;
}

std::vector<std::uint32_t> LocalIpv4Addresses() {
    std::vector<std::uint32_t> out;
    ULONG size = 16 * 1024;
    std::vector<std::uint8_t> buf(size);
    auto* aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG rc = ::GetAdaptersAddresses(AF_INET, flags, nullptr, aa, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        rc = ::GetAdaptersAddresses(AF_INET, flags, nullptr, aa, &size);
    }
    if (rc != NO_ERROR) return out;
    for (auto* a = aa; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
            const auto ip = ntohl(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr);
            if ((ip >> 24) == 127 || (ip >> 16) == 0xA9FE) continue;  // loopback, link-local
            out.push_back(ip);
        }
    }
    return out;
}

}  // namespace orbit::net
