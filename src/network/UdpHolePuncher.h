#pragma once
// R8.0: UDP hole punching, NAT keepalive and the Direct-P2P path-MTU probe, all on ONE UDP socket.
//
// Every control datagram is authenticated with a 16-byte HMAC-SHA256 tag keyed by the session's 32-byte punch
// nonce (exchanged through the P2P code / rendezvous), so random internet scanners hitting the open pinhole are
// dropped before any parsing beyond the fixed header.
//   [0..3] "OSP1"  [4] type  [5] sender role  [6..7] u16 value (seq / probed size)  [8..23] tag  [24..] padding
#include <winsock2.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <thread>
#include <vector>

#include "core/Result.h"
#include "network/StunClient.h"

namespace orbit::net {

inline constexpr std::size_t kSafeUdpPayload = 1164;    // legacy / VPN budget (udp::kMaxPlaintext): never fragments in Tailscale
inline constexpr std::size_t kDirectUdpPayload = 1380;  // Direct-P2P budget when the probe proves the path carries it
inline constexpr std::size_t kUdpGcmOverhead = 36;      // UDP-GCM header + tag around a plaintext
inline constexpr std::size_t kPunchHeaderSize = 24;

using PunchNonce = std::array<std::uint8_t, 32>;
enum class PunchRole : std::uint8_t { Host = 0, Client = 1 };
enum class PunchType : std::uint8_t { Punch = 1, PunchAck = 2, Keepalive = 3, MtuProbe = 4, MtuAck = 5 };

// Datagram I/O used by the puncher: a real socket in production, an in-memory NAT simulation in tests.
class DatagramIo {
public:
    virtual ~DatagramIo() = default;
    virtual bool Send(const Ipv4Endpoint& to, std::span<const std::uint8_t> bytes, bool dontFragment) = 0;
    struct Datagram {
        Ipv4Endpoint from;
        std::vector<std::uint8_t> bytes;
    };
    virtual std::optional<Datagram> Recv(int timeoutMs) = 0;
};

class SocketDatagramIo final : public DatagramIo {
public:
    explicit SocketDatagramIo(SOCKET s) noexcept : s_(s) {}
    bool Send(const Ipv4Endpoint& to, std::span<const std::uint8_t> bytes, bool dontFragment) override;
    std::optional<Datagram> Recv(int timeoutMs) override;

private:
    SOCKET s_;
    std::mutex sendMutex_;  // IP_DONTFRAGMENT toggling must not interleave with other sends
};

[[nodiscard]] std::vector<std::uint8_t> BuildPunchPacket(const PunchNonce& nonce, PunchType type, PunchRole role,
                                                         std::uint16_t value, std::size_t totalSize = kPunchHeaderSize);
struct PunchPacket {
    PunchType type{};
    PunchRole role{};
    std::uint16_t value = 0;
    std::size_t size = 0;
};
// nullopt for anything that is not a correctly tagged OrbitStream punch packet.
[[nodiscard]] std::optional<PunchPacket> ParsePunchPacket(const PunchNonce& nonce, std::span<const std::uint8_t> bytes);

// Answers a peer's Punch (PunchAck) and MtuProbe (MtuAck of the received size). Returns the parsed packet when it
// was an authenticated punch-family datagram from the OTHER role (callers drop it from the media path).
std::optional<PunchPacket> RespondToPunchFamily(DatagramIo& io, const DatagramIo::Datagram& d, const PunchNonce& nonce, PunchRole self);

struct PunchResult {
    Ipv4Endpoint peer;
    int attempts = 0;
    std::int64_t elapsedUs = 0;
};
// Simultaneous punch: sends Punch to every candidate every 40 ms, answers the peer's Punches, and locks onto the
// first candidate that returns an authenticated PunchAck (proof the path works in BOTH directions). Bounded by
// timeoutMs and the stop token; owns no thread and no socket.
[[nodiscard]] Result<PunchResult> PunchHole(DatagramIo& io, std::span<const Ipv4Endpoint> candidates, const PunchNonce& nonce,
                                            PunchRole self, int timeoutMs, std::stop_token stop = {});

// Probes whether `probePayload`-byte UDP-GCM plaintexts reach the peer unfragmented (DF set), up to 3 tries within
// totalMs. Returns kDirectUdpPayload on an MtuAck, otherwise kSafeUdpPayload (never stalls the session).
[[nodiscard]] std::size_t ProbeDirectMtu(DatagramIo& io, const Ipv4Endpoint& peer, const PunchNonce& nonce, PunchRole self,
                                         int totalMs = 300, std::size_t probePayload = kDirectUdpPayload);

// Periodic authenticated keepalives (default 15 s) so CGNAT pinholes never expire while waiting or idle.
class NatKeepalive {
public:
    NatKeepalive() = default;
    ~NatKeepalive() { Stop(); }
    NatKeepalive(const NatKeepalive&) = delete;
    NatKeepalive& operator=(const NatKeepalive&) = delete;
    void Start(DatagramIo& io, std::vector<Ipv4Endpoint> targets, const PunchNonce& nonce, PunchRole self, int intervalMs = 15'000);
    void Stop();
    [[nodiscard]] std::uint64_t Sent() const noexcept { return sent_.load(); }

private:
    std::jthread thread_;
    std::mutex mu_;
    std::condition_variable_any cv_;
    std::atomic<std::uint64_t> sent_{0};
};

}  // namespace orbit::net
