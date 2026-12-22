#include "network/UdpHolePuncher.h"

#include <ws2tcpip.h>

#include <algorithm>
#include <cstring>
#include <format>

#include "core/Clock.h"
#include "security/Crypto.h"

namespace orbit::net {
namespace {

constexpr std::uint8_t kMagic[4] = {'O', 'S', 'P', '1'};

std::array<std::uint8_t, 16> Tag(const PunchNonce& nonce, const std::uint8_t* header8) {
    std::array<std::uint8_t, 16> t{};
    if (auto h = security::HmacSha256(nonce, std::span<const std::uint8_t>(header8, 8))) std::memcpy(t.data(), h->data(), t.size());
    return t;
}

bool ConstantTimeEqual(const std::uint8_t* a, const std::uint8_t* b, std::size_t n) {
    std::uint8_t d = 0;
    for (std::size_t i = 0; i < n; ++i) d |= static_cast<std::uint8_t>(a[i] ^ b[i]);
    return d == 0;
}

PunchRole Other(PunchRole r) { return r == PunchRole::Host ? PunchRole::Client : PunchRole::Host; }

}  // namespace

bool SocketDatagramIo::Send(const Ipv4Endpoint& to, std::span<const std::uint8_t> bytes, bool dontFragment) {
    std::lock_guard lock(sendMutex_);
    if (dontFragment) {
        DWORD on = 1;
        (void)::setsockopt(s_, IPPROTO_IP, IP_DONTFRAGMENT, reinterpret_cast<const char*>(&on), sizeof(on));
    }
    const auto a = to.ToSockaddr();
    const int n = ::sendto(s_, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0,
                           reinterpret_cast<const sockaddr*>(&a), sizeof(a));
    if (dontFragment) {
        DWORD off = 0;
        (void)::setsockopt(s_, IPPROTO_IP, IP_DONTFRAGMENT, reinterpret_cast<const char*>(&off), sizeof(off));
    }
    return n == static_cast<int>(bytes.size());
}

std::optional<DatagramIo::Datagram> SocketDatagramIo::Recv(int timeoutMs) {
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(s_, &rd);
    timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
    if (::select(0, &rd, nullptr, nullptr, &tv) <= 0) return std::nullopt;
    Datagram d;
    d.bytes.resize(2048);
    sockaddr_in from{};
    int fl = sizeof(from);
    const int n = ::recvfrom(s_, reinterpret_cast<char*>(d.bytes.data()), static_cast<int>(d.bytes.size()), 0,
                             reinterpret_cast<sockaddr*>(&from), &fl);
    if (n <= 0) return std::nullopt;  // includes WSAECONNRESET from an ICMP port-unreachable: harmless here
    d.bytes.resize(static_cast<std::size_t>(n));
    d.from = Ipv4Endpoint::FromSockaddr(from);
    return d;
}

std::vector<std::uint8_t> BuildPunchPacket(const PunchNonce& nonce, PunchType type, PunchRole role, std::uint16_t value,
                                           std::size_t totalSize) {
    std::vector<std::uint8_t> p(std::max(totalSize, kPunchHeaderSize), 0);
    std::memcpy(p.data(), kMagic, 4);
    p[4] = static_cast<std::uint8_t>(type);
    p[5] = static_cast<std::uint8_t>(role);
    p[6] = static_cast<std::uint8_t>(value >> 8);
    p[7] = static_cast<std::uint8_t>(value);
    const auto t = Tag(nonce, p.data());
    std::memcpy(p.data() + 8, t.data(), t.size());
    return p;
}

std::optional<PunchPacket> ParsePunchPacket(const PunchNonce& nonce, std::span<const std::uint8_t> b) {
    if (b.size() < kPunchHeaderSize || std::memcmp(b.data(), kMagic, 4) != 0) return std::nullopt;
    if (b[4] < 1 || b[4] > 5 || b[5] > 1) return std::nullopt;
    const auto t = Tag(nonce, b.data());
    if (!ConstantTimeEqual(t.data(), b.data() + 8, t.size())) return std::nullopt;
    return PunchPacket{static_cast<PunchType>(b[4]), static_cast<PunchRole>(b[5]), static_cast<std::uint16_t>((b[6] << 8) | b[7]), b.size()};
}

std::optional<PunchPacket> RespondToPunchFamily(DatagramIo& io, const DatagramIo::Datagram& d, const PunchNonce& nonce, PunchRole self) {
    auto p = ParsePunchPacket(nonce, d.bytes);
    if (!p || p->role == self) return std::nullopt;  // reflections of our own packets are not the peer
    if (p->type == PunchType::Punch) {
        (void)io.Send(d.from, BuildPunchPacket(nonce, PunchType::PunchAck, self, p->value), false);
    } else if (p->type == PunchType::MtuProbe) {
        (void)io.Send(d.from, BuildPunchPacket(nonce, PunchType::MtuAck, self, static_cast<std::uint16_t>(p->size)), false);
    }
    return p;
}

Result<PunchResult> PunchHole(DatagramIo& io, std::span<const Ipv4Endpoint> candidates, const PunchNonce& nonce, PunchRole self,
                              int timeoutMs, std::stop_token stop) {
    if (candidates.empty()) return MakeError(ErrorCode::InvalidArgument, "hole punch: no peer candidates");
    const std::int64_t t0 = NowUs(), deadline = t0 + static_cast<std::int64_t>(timeoutMs) * 1000;
    std::int64_t nextSend = 0;
    PunchResult r;
    std::uint16_t seq = 0;
    while (NowUs() < deadline && !stop.stop_requested()) {
        if (NowUs() >= nextSend) {
            ++seq;
            ++r.attempts;
            const auto pkt = BuildPunchPacket(nonce, PunchType::Punch, self, seq);
            for (const auto& c : candidates) (void)io.Send(c, pkt, false);
            // R8.1: 25/s while both sides are normally punching, then 5/s for the long Mode A wait.
            nextSend = NowUs() + (NowUs() - t0 < 10'000'000 ? 40'000 : 200'000);
        }
        auto d = io.Recv(10);
        if (!d) continue;
        auto p = RespondToPunchFamily(io, *d, nonce, self);
        if (!p || p->type != PunchType::PunchAck) continue;
        // Bidirectional proof. Re-send acks so a peer whose own ack was lost still completes.
        for (int i = 0; i < 3; ++i) (void)io.Send(d->from, BuildPunchPacket(nonce, PunchType::PunchAck, self, seq), false);
        r.peer = d->from;
        r.elapsedUs = NowUs() - t0;
        return r;
    }
    return MakeError(stop.stop_requested() ? ErrorCode::Cancelled : ErrorCode::Timeout,
                     std::format("hole punch: no authenticated answer from {} candidate(s) in {} ms", candidates.size(), timeoutMs));
}

std::size_t ProbeDirectMtu(DatagramIo& io, const Ipv4Endpoint& peer, const PunchNonce& nonce, PunchRole self, int totalMs,
                           std::size_t probePayload) {
    const std::size_t datagram = probePayload + kUdpGcmOverhead;
    const std::int64_t deadline = NowUs() + static_cast<std::int64_t>(totalMs) * 1000;
    const std::int64_t gap = static_cast<std::int64_t>(totalMs) * 1000 / 3;
    std::int64_t nextSend = 0;
    int sent = 0;
    while (NowUs() < deadline) {
        if (sent < 3 && NowUs() >= nextSend) {
            (void)io.Send(peer, BuildPunchPacket(nonce, PunchType::MtuProbe, self, static_cast<std::uint16_t>(sent), datagram), true);
            ++sent;
            nextSend = NowUs() + gap;
        }
        auto d = io.Recv(5);
        if (!d) continue;
        auto p = RespondToPunchFamily(io, *d, nonce, self);  // the peer may be probing us at the same time
        if (p && p->type == PunchType::MtuAck && p->value >= datagram && d->from == peer) return probePayload;
    }
    return kSafeUdpPayload;
}

void NatKeepalive::Start(DatagramIo& io, std::vector<Ipv4Endpoint> targets, const PunchNonce& nonce, PunchRole self, int intervalMs) {
    Stop();
    thread_ = std::jthread([this, &io, targets = std::move(targets), nonce, self, intervalMs](std::stop_token st) {
        std::uint16_t seq = 0;
        while (!st.stop_requested()) {
            const auto pkt = BuildPunchPacket(nonce, PunchType::Keepalive, self, ++seq);
            for (const auto& t : targets) {
                if (io.Send(t, pkt, false)) ++sent_;
            }
            std::unique_lock lock(mu_);
            cv_.wait_for(lock, st, std::chrono::milliseconds(intervalMs), [] { return false; });
        }
    });
}

void NatKeepalive::Stop() {
    if (!thread_.joinable()) return;
    thread_.request_stop();
    cv_.notify_all();
    thread_.join();
}

}  // namespace orbit::net
