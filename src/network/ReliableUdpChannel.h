#pragma once
// R8.0: reliable, ordered byte stream over the punched UDP socket (Direct P2P, no TCP).
//
// It implements net::ByteStream, so the EXISTING stack runs on top unchanged:
//   ReliableUdpChannel -> security::TlsChannel (Schannel: ECDHE + the persistent RSA-3072 Host identity, fingerprint
//   pinning) -> net::MessageChannel -> RunClientHandshake / paired-device auth -> every control message.
//
// Segment (all integers big-endian), authenticated with a 16-byte HMAC-SHA256 tag keyed by the session punch nonce
// so off-path injection cannot desynchronise the stream (confidentiality comes from TLS above):
//   "OSR1" | type u8 | seq u32 | ack u32 (next expected) | sack u32 (bit i = seq ack+1+i received) | len u16 | tag[16] | data
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "core/ByteStream.h"
#include "network/UdpHolePuncher.h"

namespace orbit::net {

struct ReliableUdpConfig {
    std::size_t maxSegment = 1100;     // payload bytes per datagram (fits the 1164 B safe budget)
    std::uint32_t window = 256;        // segments in flight (and receive reorder window)
    std::int64_t initialRtoUs = 200'000;
    std::int64_t minRtoUs = 30'000;
    std::int64_t maxRtoUs = 2'000'000;
    std::int64_t keepaliveUs = 1'000'000;  // empty ack when idle
    std::int64_t idleTimeoutUs = 10'000'000;  // nothing from the peer -> Closed
    int maxRetransmits = 25;           // per segment, then the stream fails (dead peer)
};

struct ReliableUdpStats {
    std::uint64_t segmentsSent = 0, retransmits = 0, segmentsReceived = 0, duplicates = 0, outOfOrder = 0, rejected = 0;
    double srttMs = 0.0;
};

class ReliableUdpChannel final : public ByteStream {
public:
    // `io` must outlive the channel. Datagrams that are not ours (punch family, UDP-GCM media) go to `foreign`
    // so one socket can carry everything.
    ReliableUdpChannel(DatagramIo& io, Ipv4Endpoint peer, const PunchNonce& nonce, PunchRole self, ReliableUdpConfig cfg = {},
                       std::function<void(DatagramIo::Datagram&&)> foreign = {});
    ~ReliableUdpChannel() override;
    ReliableUdpChannel(const ReliableUdpChannel&) = delete;
    ReliableUdpChannel& operator=(const ReliableUdpChannel&) = delete;

    [[nodiscard]] Status SendAll(std::initializer_list<std::span<const std::uint8_t>> parts) override;
    [[nodiscard]] Result<std::size_t> Receive(std::span<std::uint8_t> buffer, std::uint32_t timeoutMs) override;
    void Shutdown() noexcept override;

    [[nodiscard]] ReliableUdpStats Stats() const;
    [[nodiscard]] const Ipv4Endpoint& Peer() const noexcept { return peer_; }

private:
    enum : std::uint8_t { kData = 1, kAck = 2, kFin = 3 };
    struct Outgoing {
        std::vector<std::uint8_t> data;
        std::int64_t lastSentUs = 0;
        int sends = 0;
    };
    void Run(std::stop_token st);
    std::vector<std::uint8_t> Encode(std::uint8_t type, std::uint32_t seq, std::span<const std::uint8_t> data) const;  // mu_ held
    void SendRaw(std::uint8_t type, std::uint32_t seq, std::span<const std::uint8_t> data);  // mu_ held
    void OnDatagram(DatagramIo::Datagram&& d);
    void Fail(std::string why);  // mu_ held

    DatagramIo& io_;
    const Ipv4Endpoint peer_;
    const PunchNonce nonce_;
    const PunchRole self_;
    const ReliableUdpConfig cfg_;
    std::function<void(DatagramIo::Datagram&&)> foreign_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    // send side
    std::uint32_t nextSeq_ = 1, sndUna_ = 1;
    std::map<std::uint32_t, Outgoing> unacked_;
    std::deque<std::vector<std::uint8_t>> pending_;  // segmented, waiting for window
    std::int64_t rtoUs_;
    double srttUs_ = 0, rttvarUs_ = 0;
    std::int64_t lastTxUs_ = 0;
    // receive side
    std::uint32_t rcvNext_ = 1;
    std::map<std::uint32_t, std::vector<std::uint8_t>> reorder_;
    std::deque<std::uint8_t> inbox_;
    std::int64_t lastRxUs_;
    bool peerFin_ = false, localShutdown_ = false, flushed_ = false;
    std::string failure_;
    ReliableUdpStats stats_;
    std::jthread thread_;  // last: stopped first
};

}  // namespace orbit::net
