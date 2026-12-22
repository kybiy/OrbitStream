#pragma once

// R5.3 experimental encrypted UDP media transport.
//
// TCP/TLS stays the authoritative control plane (pairing, auth, session setup, input, StopGameRequest) and
// the fallback media path. After authentication the Host may offer (over TLS) a per-session ephemeral
// AES-256-GCM key, a random sessionId and a UDP port. Media (video, audio, ping/pong) then travels in
// datagrams of at most kMaxDatagram bytes (no IP fragmentation over Tailscale / WireGuard / Radmin):
//
//   header (20 B, authenticated as AAD): magic u32 "OUDP" | sessionId u32 | channel u8 | direction u8 |
//                                        reserved u16 (0) | seq u64 (monotonic per direction, never reused)
//   ciphertext | tag (16 B)
//
// Nonce (96 bit) = direction u8 | 0 0 0 | seq u64: unique per (key, direction, seq). Receivers reject
// replays with a bounded 128-entry sliding window. No FEC / NACK / congestion control (R5.4): an
// unrecovered video loss drops the broken P-frame chain and asks for an IDR.
//
// Nothing in this module logs keys or plaintext.

#include <winsock2.h>
#include <ws2tcpip.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "core/Result.h"
#include "network/Protocol.h"
#include "network/UdpRecovery.h"

namespace orbit::net::udp {

inline constexpr std::uint32_t kMagic = 0x5044554F;  // bytes 'O' 'U' 'D' 'P'
inline constexpr std::size_t kHeaderSize = 20;
inline constexpr std::size_t kTagSize = 16;
inline constexpr std::size_t kKeySize = 32;
inline constexpr std::size_t kMaxDatagram = 1200;
inline constexpr std::size_t kMaxPlaintext = kMaxDatagram - kHeaderSize - kTagSize;  // 1164
inline constexpr std::size_t kVideoFragHeader = 9;
inline constexpr std::size_t kMaxVideoFragData = kMaxPlaintext - kVideoFragHeader;   // 1155
// R8.0: Direct-P2P budget, used only after ProbeDirectMtu proved the path (1380 + 36 = 1416 B datagram + 28 B IPv4/UDP
// = 1444 B, under the measured >= 1480 B internet path MTU). Receivers always accept up to this size.
inline constexpr std::size_t kMaxDirectPlaintext = 1380;
inline constexpr std::size_t kMaxDirectDatagram = kMaxDirectPlaintext + kHeaderSize + kTagSize;  // 1416
inline constexpr std::size_t kMaxDirectVideoFragData = kMaxDirectPlaintext - kVideoFragHeader;
inline constexpr std::size_t kReplayWindow = 128;

// R5.4 MTU audit (IPv6 + Tailscale/WireGuard is the tightest path the Client uses):
//   Tailscale TUN MTU = 1280 (inner IPv6 packet). Inner packet = IPv6 40 + UDP 8 + datagram.
//   kMaxDatagram 1200 -> 1248 B on the TUN, 32 B of headroom; WireGuard adds its 32 B + outer IP/UDP
//   (60/80 B) *outside* the 1280, so the outer packet is <= 1360 B, below every 1400+ physical MTU
//   (PPPoE 1492, Ethernet 1500). Radmin (IPv4, MTU 1500) has more room. The datagram never fragments,
//   so MTU is not a freeze cause; the limit stays 1200 for compatibility with R5.3 peers.
inline constexpr std::size_t kIpv6UdpOverhead = 40 + 8;
inline constexpr std::size_t kTailscaleTunMtu = 1280;
static_assert(kMaxDatagram + kIpv6UdpOverhead <= kTailscaleTunMtu, "UDP datagram would fragment inside Tailscale (IPv6)");

// Socket buffers: Windows defaults (64 KB) cannot absorb one paced IDR plus jitter.
inline constexpr int kSocketRcvBufBytes = 8 * 1024 * 1024;  // R8.1: 8 / 4 MiB absorb 120 fps bursts at 50 Mbps
inline constexpr int kSocketSndBufBytes = 4 * 1024 * 1024;

enum class Channel : std::uint8_t {
    Probe = 1, ProbeAck = 2, Video = 3, Audio = 4, Ping = 5, Pong = 6,
    Nack = 7, Feedback = 8, VideoParity = 9,  // R5.4, only between v2 peers (R5.3 rejects them as malformed)
};
enum class Direction : std::uint8_t { HostToClient = 1, ClientToHost = 2 };
[[nodiscard]] bool IsKnownChannel(std::uint8_t c) noexcept;

using Key = std::array<std::uint8_t, kKeySize>;

// ---- AES-256-GCM (Windows CNG BCrypt) -------------------------------------------------------
class GcmCipher {
public:
    static Result<std::unique_ptr<GcmCipher>> Create(std::span<const std::uint8_t> key);
    ~GcmCipher();
    GcmCipher(const GcmCipher&) = delete;
    GcmCipher& operator=(const GcmCipher&) = delete;

    // out = ciphertext || tag (plaintext.size() + kTagSize bytes appended to `out`).
    [[nodiscard]] Status Seal(std::span<const std::uint8_t, 12> nonce, std::span<const std::uint8_t> aad,
                              std::span<const std::uint8_t> plaintext, std::vector<std::uint8_t>& out);
    // in = ciphertext || tag. AuthFailed on any tampering (tag, AAD, ciphertext, nonce).
    [[nodiscard]] Status Open(std::span<const std::uint8_t, 12> nonce, std::span<const std::uint8_t> aad,
                              std::span<const std::uint8_t> in, std::vector<std::uint8_t>& plaintext);

private:
    GcmCipher() = default;
    void* alg_ = nullptr;  // BCRYPT_ALG_HANDLE
    void* key_ = nullptr;  // BCRYPT_KEY_HANDLE
    std::vector<std::uint8_t> keyObject_;
    std::mutex mutex_;
};

// ---- anti-replay ------------------------------------------------------------------------------
enum class ReplayVerdict : std::uint8_t { Fresh, Duplicate, TooOld };
class ReplayWindow {
public:
    [[nodiscard]] ReplayVerdict Check(std::uint64_t seq) const noexcept;
    void Commit(std::uint64_t seq) noexcept;  // call only after successful authentication
    [[nodiscard]] std::uint64_t Highest() const noexcept { return highest_; }

private:
    std::uint64_t highest_ = 0;
    std::array<std::uint64_t, kReplayWindow / 64> bits_{};  // bit i = highest_ - i received
};

struct PacketHeader {
    std::uint32_t sessionId = 0;
    Channel channel = Channel::Probe;
    Direction direction = Direction::HostToClient;
    std::uint64_t seq = 0;
};
[[nodiscard]] std::array<std::uint8_t, kHeaderSize> EncodePacketHeader(const PacketHeader& h);
[[nodiscard]] Result<PacketHeader> DecodePacketHeader(std::span<const std::uint8_t> datagram);

enum class OpenError : std::uint8_t { None, Malformed, WrongSession, WrongDirection, Duplicate, TooOld, AuthFailed };
struct Opened {
    PacketHeader header;
    std::vector<std::uint8_t> plaintext;
};

// One direction-aware crypto endpoint: seals with its own direction and opens only the peer's direction.
class CryptoSession {
public:
    static Result<std::unique_ptr<CryptoSession>> Create(const Key& key, std::uint32_t sessionId, Direction self);
    // Returns a complete datagram (<= kMaxDatagram) or InvalidArgument if plaintext > kMaxPlaintext.
    [[nodiscard]] Result<std::vector<std::uint8_t>> Seal(Channel channel, std::span<const std::uint8_t> plaintext);
    [[nodiscard]] std::optional<Opened> Open(std::span<const std::uint8_t> datagram, OpenError& error);

    struct Counters {
        std::uint64_t sealed = 0, opened = 0, malformed = 0, wrongSession = 0, replayRejects = 0, authFailures = 0;
        std::uint64_t highestPeerSeq = 0;
    };
    [[nodiscard]] Counters Stats() const;

private:
    CryptoSession() = default;
    std::unique_ptr<GcmCipher> sealCipher_, openCipher_;
    std::uint32_t sessionId_ = 0;
    Direction self_ = Direction::HostToClient;
    std::atomic<std::uint64_t> nextSeq_{1};
    mutable std::mutex rxMutex_;
    ReplayWindow window_;
    Counters counters_;
    std::atomic<std::uint64_t> sealed_{0};
};

// ---- video fragmentation / reassembly --------------------------------------------------------
// Fragment header (9 B): frameId u32 | index u16 | count u16 | flags u8 (bit0 = keyframe).
// The reassembled payload is exactly the TCP VideoFrame payload (VideoFrameHeaderMsg || bitstream).
inline constexpr std::uint8_t kFragFlagKeyframe = 1u << 0;
[[nodiscard]] Result<std::vector<std::vector<std::uint8_t>>> FragmentVideo(std::uint32_t frameId, bool keyframe,
                                                                         std::span<const std::uint8_t> header,
                                                                         std::span<const std::uint8_t> bitstream,
                                                                         std::size_t maxFragData = kMaxVideoFragData);

// ---- R5.4 Stage 2: adaptive interleaved XOR FEC ------------------------------------------------
// Parity datagram (channel VideoParity, H->C, only to v2 peers):
//   frameId u32 | dataCount u16 | parityIndex u8 | parityCount u8 | flags u8 (bit0 key) | lenXor u16 | xor[]
// Interleaving: parity j covers data fragments {i : i % parityCount == j}; any burst of up to parityCount
// consecutive lost data fragments is fully recoverable (one loss per group). xor[] is the XOR of the group's
// fragment data padded to its longest member; lenXor is the XOR of their lengths. Cost: one XOR pass over
// the frame on each side (no Reed-Solomon, no external dependency; cheap on the i5-3470 client).
inline constexpr std::size_t kParityHeader = 11;
inline constexpr std::size_t kMaxFecFragData = kMaxPlaintext - kParityHeader;  // 1153: data fragments when FEC is on
inline constexpr std::size_t kMaxParityPerFrame = 64;

// Parity datagrams per frame for a measured loss rate. Conservative: none for P-frames and ~4 % for IDRs at
// ~0 % loss, rising with loss, hard-capped at 25 % of the frame so FEC can never double the bitrate.
[[nodiscard]] std::uint8_t ChooseParityCount(std::size_t dataCount, double lossPct, bool keyframe) noexcept;
// Parity plaintexts for `dataFrags` (complete fragments with their 9 B header, as FragmentVideo returns).
[[nodiscard]] std::vector<std::vector<std::uint8_t>> BuildParity(const std::vector<std::vector<std::uint8_t>>& dataFrags,
                                                                 std::uint8_t parityCount);

// ---- R5.4 Stage 2: selective NACK ---------------------------------------------------------------
// Nack datagram (channel Nack, C->H): version u8 (1) | entryCount u8 | entries:
//   frameId u32 | flags u8 (bit0 = whole frame: every fragment, count unknown) | n u8 | index u16 [n]
struct NackEntry {
    std::uint32_t frameId = 0;
    bool wholeFrame = false;
    std::vector<std::uint16_t> indices;
};
inline constexpr std::size_t kMaxNackIndicesPerEntry = 96;
[[nodiscard]] std::vector<std::vector<std::uint8_t>> EncodeNacks(const std::vector<NackEntry>& entries);  // one or more datagrams
[[nodiscard]] Result<std::vector<NackEntry>> DecodeNack(std::span<const std::uint8_t> p);

// Loss feedback (channel Feedback, C->H, every 500 ms): cumulative client counters.
struct UdpFeedback {
    std::uint64_t datagramsReceived = 0, lostDatagrams = 0, framesDelivered = 0, framesIncomplete = 0;
    std::uint64_t fecRecovered = 0, nackRecoveredFragments = 0;
    std::uint32_t rttUs = 0;
};
[[nodiscard]] std::vector<std::uint8_t> EncodeFeedback(const UdpFeedback& f);
[[nodiscard]] Result<UdpFeedback> DecodeFeedback(std::span<const std::uint8_t> p);

// Host: recently sent data fragments, bounded by age, frames and bytes, for NACK retransmission.
class RetransmitBuffer {
public:
    struct Limits {
        std::int64_t maxAgeUs = 250'000;
        std::size_t maxFrames = 32;
        std::size_t maxBytes = 6u * 1024u * 1024u;
    };
    RetransmitBuffer() = default;
    explicit RetransmitBuffer(Limits l) : limits_(l) {}
    void Store(std::uint32_t frameId, const std::vector<std::vector<std::uint8_t>>& frags, std::int64_t nowUs);
    // Fragments to resend for one NACK entry (bounded); entries / indices not (or no longer) held are skipped.
    // A fragment resent less than minResendGapUs ago is not resent again (duplicate NACK protection).
    [[nodiscard]] std::vector<std::vector<std::uint8_t>> Lookup(const NackEntry& e, std::int64_t nowUs, std::int64_t minResendGapUs,
                                                                std::uint64_t& missing);
    void Prune(std::int64_t nowUs);
    void SetLimits(Limits l) noexcept { limits_ = l; }  // R8.1: applied on the next Store
    [[nodiscard]] const Limits& GetLimits() const noexcept { return limits_; }
    [[nodiscard]] std::size_t Frames() const noexcept { return frames_.size(); }
    [[nodiscard]] std::size_t Bytes() const noexcept { return bytes_; }

private:
    struct Held {
        std::int64_t sentUs = 0;
        std::vector<std::vector<std::uint8_t>> frags;
        std::vector<std::int64_t> lastResendUs;
        std::size_t bytes = 0;
    };
    Limits limits_{};
    std::map<std::uint32_t, Held> frames_;
    std::size_t bytes_ = 0;
};

// R8.1: retransmit ring and NACK budget per frame rate. Below 90 fps exactly the R5.4 values (32 frames / 6 MiB,
// 1500/s); from 90 fps 64 frames / 12 MiB (250 ms at 120 fps is 30 frames) and 25 resends/s per fps, up to 3000/s.
[[nodiscard]] constexpr RetransmitBuffer::Limits RetransmitLimitsForFps(std::uint32_t fps) noexcept {
    return fps >= 90 ? RetransmitBuffer::Limits{250'000, 64, 12u * 1024u * 1024u} : RetransmitBuffer::Limits{};
}
[[nodiscard]] constexpr double NackResendRateForFps(std::uint32_t fps) noexcept {
    return fps >= 90 ? std::min(3000.0, 25.0 * fps) : 1500.0;
}

// Host: retransmission budget against NACK amplification storms.
class TokenBucket {
public:
    TokenBucket(double ratePerSec, double burst) : rate_(ratePerSec), burst_(burst), tokens_(burst) {}
    [[nodiscard]] bool Take(std::int64_t nowUs, double n = 1.0) noexcept {
        if (lastUs_ != 0 && nowUs > lastUs_) tokens_ = std::min(burst_, tokens_ + rate_ * static_cast<double>(nowUs - lastUs_) / 1e6);
        lastUs_ = nowUs;
        if (tokens_ < n) return false;
        tokens_ -= n;
        return true;
    }
    void SetRate(double ratePerSec, double burst) noexcept {
        rate_ = ratePerSec;
        burst_ = burst;
        tokens_ = std::min(tokens_, burst_);
    }
    [[nodiscard]] double RatePerSec() const noexcept { return rate_; }

private:
    double rate_, burst_, tokens_;
    std::int64_t lastUs_ = 0;
};

struct ReassemblyLimits {
    std::size_t maxFramesInFlight = 16;
    std::size_t maxBufferedBytes = 16u * 1024u * 1024u;
    std::size_t maxFrameBytes = kMaxVideoPayload;
    std::int64_t maxAgeUs = 250'000;      // an incomplete frame older than this is lost
    std::int64_t reorderWaitUs = 30'000;  // after a newer frame completes, wait this long for stragglers
    // R5.4: report needKeyframe on EVERY dropped frame while the chain is broken (the caller's
    // KeyframeRequestPolicy rate-limits). R5.3 (false) reported it only on the transition into the broken
    // state: when the requested IDR itself was lost no further request was ever made (infinite GOP) and
    // video froze for good. Kept only to reproduce the R5.3 freeze in tests.
    bool signalEveryLoss = true;
    // R5.4: start in "awaiting keyframe" (the Host sends an IDR when UDP becomes active), so a P-frame
    // that continues the TCP chain is never decoded out of order across the transport switch.
    bool startAwaitingKeyframe = false;
    // R5.4 Stage 2: selective NACK with a recovery deadline (only towards a v2 host).
    bool nackEnabled = false;
    std::int64_t nackDelayUs = 6'000;        // a frame silent this long (or followed by a newer frame) has real gaps
    std::int64_t nackDeadlineUs = 200'000;   // never ask for a frame older than this (it would be stale anyway)
    std::uint32_t maxNackAttempts = 2;
    // R5.4.1: once the frame's tail (last data fragment or last parity) has arrived, its gaps are real after a
    // 1.5 ms reorder guard instead of nackDelayUs of silence; retries every max(16 ms, 1.5 RTT + 6 ms) instead of
    // max(20 ms, 1.5 RTT + 10 ms). false = R5.4 timing (kept for the before/after benchmark).
    bool fastNackDetect = true;
    std::int64_t tailGuardUs = 1'500;
};

// R8.1: receive window for the stream's frame rate. Below 90 fps `base` is returned unchanged. From 90 fps the frames
// come closer together, so the waits shrink with the frame interval T, and the recovery deadline is kept below what the
// in-flight window can hold ((slots - 2) * T): a frame waiting for its retransmission is never evicted by the frames
// behind it. 16 slots normally; a long path (RTT > ~60 ms) gets more, up to 32, or a NACK could not make it in time.
[[nodiscard]] ReassemblyLimits LimitsForFps(const ReassemblyLimits& base, std::uint32_t fps, std::int64_t rttUs) noexcept;

struct ReassembledFrame {
    std::uint32_t frameId = 0;
    bool keyframe = false;
    std::vector<std::uint8_t> payload;
};

struct ReassemblyOutput {
    std::vector<ReassembledFrame> frames;  // complete, in frameId order, never partial or after a broken chain
    std::uint32_t lostFrames = 0;
    bool needKeyframe = false;
    bool keyframeDelivered = false;
};

// Why an incomplete frame was given up (R5.4 diagnostics).
enum class IncompleteReason : std::uint8_t { Expired, ReorderTimeout, SupersededByKeyframe, EvictedForLimits };

class FrameReassembler {
public:
    explicit FrameReassembler(ReassemblyLimits limits = {}) : base_(limits), limits_(limits), broken_(limits.startAwaitingKeyframe) {}
    void Add(std::span<const std::uint8_t> fragment, std::int64_t nowUs, ReassemblyOutput& out);
    void AddParity(std::span<const std::uint8_t> parity, std::int64_t nowUs, ReassemblyOutput& out);  // R5.4 FEC
    void Poll(std::int64_t nowUs, ReassemblyOutput& out);
    void Reset();
    [[nodiscard]] bool AwaitingKeyframe() const noexcept { return broken_; }
    void SetRttUs(std::int64_t rttUs) noexcept {
        rttUs_ = std::max<std::int64_t>(0, rttUs);
        if (fps_ >= 90) limits_ = LimitsForFps(base_, fps_, rttUs_);
    }
    // R8.1: StreamConfig.fps (60 / 90 / 120); safe while frames are in flight.
    void SetTargetFps(std::uint32_t fps) noexcept {
        fps_ = fps;
        limits_ = LimitsForFps(base_, fps_, rttUs_);
    }
    [[nodiscard]] const ReassemblyLimits& Limits() const noexcept { return limits_; }
    // R5.4: missing fragments of in-flight frames that are still worth asking for (within the deadline,
    // attempts left, retry spacing respected). Empty when NACK is disabled.
    [[nodiscard]] std::vector<NackEntry> CollectNacks(std::int64_t nowUs);
    [[nodiscard]] std::int64_t RecoveryWaitUs() const noexcept;

    struct Counters {
        std::uint64_t completed = 0, delivered = 0, incomplete = 0, droppedBrokenChain = 0, malformed = 0,
                      duplicateFragments = 0, late = 0, evictedForLimits = 0;
        // R5.4: incomplete = expired + reorderTimeout + superseded + evictedForLimits
        std::uint64_t incompleteExpired = 0, incompleteReorderTimeout = 0, incompleteSuperseded = 0;
        std::uint64_t missingFragmentsAtDrop = 0;  // fragments that never arrived in given-up frames
        std::uint64_t keyframesDelivered = 0;
        // R5.4 Stage 2
        std::uint64_t parityReceived = 0, fecRecovered = 0, fecRejected = 0;
        std::uint64_t nackRequestedFragments = 0, nackRequestedFrames = 0, nackRecoveredFragments = 0, nackRecoveredFrames = 0;
    };
    [[nodiscard]] const Counters& Stats() const noexcept { return counters_; }
    [[nodiscard]] std::size_t BufferedBytes() const noexcept { return bufferedBytes_; }
    [[nodiscard]] std::size_t PendingFrames() const noexcept { return pending_.size(); }

private:
    struct Partial {
        std::uint16_t count = 0;
        std::uint16_t received = 0;
        bool keyframe = false;
        std::vector<std::vector<std::uint8_t>> parts;
        std::size_t bytes = 0;
        std::int64_t firstUs = 0;
        std::int64_t completedUs = 0;
        std::int64_t lastArrivalUs = 0;
        // FEC
        std::uint8_t parityCount = 0;
        std::vector<std::vector<std::uint8_t>> parity;
        std::vector<std::uint16_t> parityLenXor;
        std::size_t parityBytes = 0;
        // NACK
        std::vector<bool> nacked;
        std::uint32_t nackAttempts = 0;
        std::int64_t lastNackUs = 0;
        [[nodiscard]] bool Complete() const noexcept { return received == count; }
    };
    struct Absent {  // a frame of which not a single datagram arrived (count unknown)
        std::int64_t noticedUs = 0;
        std::uint32_t attempts = 0;
        std::int64_t lastNackUs = 0;
    };
    // Returns the partial for `id`, creating it; nullptr (counted) when the metadata is inconsistent / too old.
    Partial* Slot(std::uint32_t id, std::uint16_t count, bool keyframe, std::int64_t nowUs);
    void StoreFragment(Partial& p, std::uint16_t idx, std::span<const std::uint8_t> data, std::int64_t nowUs);
    void TryRecover(Partial& p, std::size_t group, std::int64_t nowUs);
    void Drain(std::int64_t nowUs, ReassemblyOutput& out);
    void DropHead(ReassemblyOutput& out, IncompleteReason reason);

    ReassemblyLimits base_;    // as configured (60 fps values)
    ReassemblyLimits limits_;  // R8.1: base_ scaled to the stream frame rate
    std::uint32_t fps_ = 60;
    std::map<std::uint32_t, Partial> pending_;
    std::map<std::uint32_t, Absent> absent_;
    std::optional<std::uint32_t> nextId_;
    std::size_t bufferedBytes_ = 0;
    bool broken_ = false;  // a frame was lost: drop non-key frames until a keyframe
    std::int64_t rttUs_ = 40'000;
    Counters counters_;
};

// ---- impairment (tests / synthetic validation only) ------------------------------------------
// R7.0 (tests only): process-wide UDP blackhole, survives the UDP endpoints being recreated by a re-probe.
[[nodiscard]] inline std::atomic<bool>& TestBlackholeAll() noexcept {
    static std::atomic<bool> all{false};
    return all;
}

struct Impairment {
    std::atomic<bool> blackholeRx{false};
    std::atomic<bool> blackholeTx{false};
    std::atomic<std::uint32_t> lossPerMille{0};  // deterministic LCG loss on receive
    std::atomic<std::uint32_t> lcg{0x1234567u};
    std::atomic<std::uint32_t> dropChannelMask{0};  // R5.4: bit (1 << channel) drops that channel on receive
    std::atomic<std::uint32_t> reorderPerMille{0};  // R5.4: hold a datagram back and deliver it after the next one
    std::atomic<std::uint32_t> burstStartPerMille{0};  // R5.4: start of a 2-3 datagram loss burst (per mille)
    std::uint32_t burstLeft = 0;  // receive thread only
    [[nodiscard]] bool TxBlocked() const noexcept { return blackholeTx.load() || TestBlackholeAll().load(); }
    bool Reorder() noexcept;
    bool DropRx() noexcept;
    bool DropChannel(std::uint8_t channel) const noexcept {
        return channel < 32 && ((dropChannelMask.load() >> channel) & 1u) != 0;
    }
};

// ---- UDP socket --------------------------------------------------------------------------------
class UdpSocket {
public:
    UdpSocket() = default;
    ~UdpSocket();
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;
    // Binds to address ("0.0.0.0", "127.0.0.1", "::", an adapter IP) with port 0 = ephemeral.
    static Result<std::unique_ptr<UdpSocket>> Bind(const std::string& address, std::uint16_t port);
    static Result<sockaddr_storage> Resolve(const std::string& address, std::uint16_t port);
    [[nodiscard]] Status SendTo(const sockaddr_storage& to, std::span<const std::uint8_t> data);
    // nullopt on timeout.
    [[nodiscard]] Result<std::optional<std::size_t>> RecvFrom(std::span<std::uint8_t> buffer, std::uint32_t timeoutMs,
                                                              sockaddr_storage& from);
    [[nodiscard]] std::uint16_t LocalPort() const noexcept { return localPort_; }
    void Shutdown() noexcept;
    // R8.0: a socket with no OS handle. Sends go through `send`; the UdpMux that owns the punched socket pushes inbound
    // datagrams with PushVirtual(). Lets UDP-GCM media share the ONE punched port with the reliable control stream.
    static std::unique_ptr<UdpSocket> CreateVirtual(std::function<bool(const sockaddr_storage&, std::span<const std::uint8_t>)> send,
                                                    std::uint16_t localPort, std::function<void(UdpSocket*)> onClose = {});
    void PushVirtual(const sockaddr_storage& from, std::span<const std::uint8_t> data);
    // Effective sizes read back with getsockopt after setting kSocketRcvBufBytes / kSocketSndBufBytes.
    [[nodiscard]] int RcvBufBytes() const noexcept { return rcvBuf_; }
    [[nodiscard]] int SndBufBytes() const noexcept { return sndBuf_; }

private:
    SOCKET s_ = INVALID_SOCKET;
    std::uint16_t localPort_ = 0;
    int rcvBuf_ = 0, sndBuf_ = 0;
    int family_ = AF_INET;
    std::atomic<bool> shutdown_{false};
    std::function<bool(const sockaddr_storage&, std::span<const std::uint8_t>)> virtualSend_;
    std::function<void(UdpSocket*)> virtualClose_;
    std::mutex vmu_;
    std::condition_variable vcv_;
    std::deque<std::pair<sockaddr_storage, std::vector<std::uint8_t>>> vq_;
};


struct MediaCounters {
    std::uint64_t datagramsSent = 0, datagramsReceived = 0, bytesSent = 0, sendErrors = 0;
    std::uint64_t replayRejects = 0, authFailures = 0, malformed = 0, wrongSession = 0;
    std::uint64_t lostDatagrams = 0;          // gaps in the peer's sequence (estimate)
    std::uint64_t framesCompleted = 0, framesIncomplete = 0, framesDroppedBrokenChain = 0;
    std::uint64_t audioPackets = 0;
    std::int64_t lastRxUs = 0;
    // R5.4
    std::uint64_t videoFragmentsReceived = 0, framesDelivered = 0, keyframesDelivered = 0, keyframeRequests = 0;
    std::uint64_t incompleteExpired = 0, incompleteReorderTimeout = 0, incompleteSuperseded = 0, incompleteEvicted = 0;
    std::uint64_t missingFragmentsAtDrop = 0, fragmentsMalformed = 0, fragmentsDuplicate = 0, fragmentsLate = 0;
    std::uint64_t videoFramesSent = 0, pacedFrames = 0;
    std::int64_t maxPaceSpreadUs = 0;
    int rcvBufBytes = 0, sndBufBytes = 0;
    bool awaitingKeyframe = false;
    // R5.4 Stage 2 (client: own counters; host: nack service + last client feedback)
    std::uint64_t parityReceived = 0, fecRecovered = 0, fecRejected = 0, paritySent = 0;
    std::uint64_t nackRequestedFragments = 0, nackRecoveredFragments = 0, nackRecoveredFrames = 0, nackDatagramsSent = 0;
    std::uint64_t nackReceived = 0, nackResent = 0, nackMissing = 0, nackRateLimited = 0;
    double feedbackLossPct = 0;  // host: EWMA of the loss the client reports
    UdpFeedback feedback{};      // host: last cumulative client report
    std::uint64_t feedbackReports = 0;
};

// Host side: one per authenticated TLS session. The client's endpoint is learned only from an
// authenticated probe (and follows later authenticated datagrams, e.g. NAT rebinding).
class UdpMediaServer {
public:
    struct Callbacks {
        std::function<void(std::span<const std::uint8_t> pingPayload)> onPing;  // informational (Pong is sent automatically)
        std::function<void(std::span<const std::uint8_t> pongPayload)> onPong;
    };
    static Result<std::unique_ptr<UdpMediaServer>> Create(const std::string& bindAddress, Callbacks callbacks,
                                                          std::unique_ptr<UdpSocket> external = nullptr);
    ~UdpMediaServer();

    [[nodiscard]] const UdpOfferMsg& Offer() const noexcept { return offer_; }  // contains the key: never log
    [[nodiscard]] bool PeerValidated() const noexcept { return peerValid_.load(); }
    [[nodiscard]] Status SendVideo(std::span<const std::uint8_t> header, std::span<const std::uint8_t> bitstream, bool keyframe);
    [[nodiscard]] Status SendAudio(std::span<const std::uint8_t> header, std::span<const std::uint8_t> data);
    [[nodiscard]] Status SendPing(std::span<const std::uint8_t> payload);
    [[nodiscard]] Status SendPong(std::span<const std::uint8_t> payload);
    [[nodiscard]] MediaCounters Stats() const;
    Impairment& TestImpairment() noexcept { return impairment_; }
    void Stop();
    // R5.4 micro-pacing of multi-fragment video frames (on by default). R8.1: cfg.fps also sizes the retransmit ring
    // and the NACK budget.
    void SetPacing(const PaceConfig& cfg);
    void SetPacingEnabled(bool on) noexcept { pacingEnabled_ = on; }
    // R5.4 Stage 2: the client is v2 (understands parity, sends NACK / feedback). FEC and NACK service
    // are on by default for v2 peers; the switches exist for the synthetic comparisons.
    void SetPeerV2(bool v2) noexcept { peerV2_ = v2; }
    void SetFecEnabled(bool on) noexcept { fecEnabled_ = on; }
    // R8.0: UDP plaintext budget for video fragments: kMaxPlaintext (1164, default, VPN-safe) or kMaxDirectPlaintext
    // (1380) after a successful Direct-P2P MTU probe. Any other value is clamped to the safe budget.
    void SetPayloadBudget(std::size_t bytes) noexcept { payloadBudget_ = bytes == kMaxDirectPlaintext ? kMaxDirectPlaintext : kMaxPlaintext; }
    [[nodiscard]] std::size_t PayloadBudget() const noexcept { return payloadBudget_.load(); }
    void SetNackEnabled(bool on) noexcept { nackEnabled_ = on; }

private:
    UdpMediaServer() = default;
    void RecvLoop(std::stop_token st);
    void PacerLoop(std::stop_token st);
    Status SendRaw(Channel ch, std::span<const std::uint8_t> plaintext);

    struct Paced {
        std::vector<std::uint8_t> plaintext;
        std::int64_t dueUs = 0;
        Channel channel = Channel::Video;
    };
    std::mutex pacerMutex_;
    std::condition_variable_any pacerCv_;
    std::deque<Paced> paced_;
    std::size_t pacedBytes_ = 0;
    std::int64_t lastDueUs_ = 0;
    PaceConfig pace_{};
    std::atomic<bool> pacingEnabled_{true};
    std::atomic<bool> asyncSendFailed_{false};
    std::atomic<std::uint64_t> videoFramesSent_{0}, pacedFrames_{0};
    std::atomic<std::int64_t> maxSpreadUs_{0};
    std::atomic<bool> peerV2_{false}, fecEnabled_{true}, nackEnabled_{true};
    std::atomic<std::size_t> payloadBudget_{kMaxPlaintext};  // R8.0
    std::atomic<std::uint64_t> paritySent_{0}, nackReceived_{0}, nackResent_{0}, nackMissing_{0}, nackRateLimited_{0};
    mutable std::mutex fbMutex_;
    UdpFeedback feedback_{};
    std::uint64_t feedbackReports_ = 0;
    double lossEwmaPct_ = 0;
    std::mutex rtxMutex_;
    RetransmitBuffer rtx_;
    TokenBucket rtxBudget_{1500.0, 200.0};  // <= 1500 resent datagrams/s (~14 Mbit/s), burst 200
    void HandleNack(std::span<const std::uint8_t> payload, std::int64_t nowUs);
    void HandleFeedback(std::span<const std::uint8_t> payload);
    // R5.4.4: Stop() is idempotent and safe to call concurrently: the first caller signals every worker
    // (stop tokens, socket shutdown flag, condition variable, stop event), then joins both threads; later or
    // concurrent callers return once that is done. Send* fail fast after Stop.
    std::mutex stopMutex_;
    std::atomic<bool> stopped_{false};
    void* stopEvent_ = nullptr;  // manual-reset event: interrupts the pacer's high-resolution timer wait
    std::jthread pacer_;

    UdpOfferMsg offer_{};
    Callbacks callbacks_;
    std::unique_ptr<UdpSocket> socket_;
    std::unique_ptr<CryptoSession> crypto_;
    mutable std::mutex peerMutex_;
    sockaddr_storage peer_{};
    std::atomic<bool> peerValid_{false};
    std::atomic<std::uint32_t> nextFrameId_{1};
    std::atomic<std::uint64_t> sent_{0}, sentBytes_{0}, sendErrors_{0};
    std::atomic<std::int64_t> lastRxUs_{0};
    std::atomic<std::uint64_t> received_{0};
    Impairment impairment_;
    std::jthread thread_;
};

// Client side.
class UdpMediaClient {
public:
    struct Callbacks {
        // Complete, in-order video payload (VideoFrameHeaderMsg || bitstream); never partial or corrupt.
        std::function<void(std::vector<std::uint8_t> payload, bool keyframe)> onVideo;
        std::function<void(std::span<const std::uint8_t> audioPayload)> onAudio;  // AudioFrameHeaderMsg || opus
        std::function<void(std::span<const std::uint8_t> pongPayload)> onPong;
        // Send a KeyframeRequest now. Already rate-limited by the internal KeyframeRequestPolicy (cooldown,
        // deferral, retry while no keyframe arrives): the caller must not add another cooldown.
        std::function<void()> onVideoLoss;
    };
    static Result<std::unique_ptr<UdpMediaClient>> Create(const std::string& hostAddress, const UdpOfferMsg& offer,
                                                          Callbacks callbacks, ReassemblyLimits limits = {},
                                                          std::unique_ptr<UdpSocket> external = nullptr);
    ~UdpMediaClient();
    // Bidirectional authenticated probe. Ok when an authenticated ProbeAck arrived within timeoutMs; the
    // receive thread then keeps running. Timeout when UDP is blocked (fall back to TCP).
    [[nodiscard]] Status Probe(std::uint32_t timeoutMs = 1500);
    [[nodiscard]] Status SendPing(std::span<const std::uint8_t> payload);
    [[nodiscard]] MediaCounters Stats() const;
    Impairment& TestImpairment() noexcept { return impairment_; }
    void Stop();
    // R5.4: UDP media became active: wait for the Host's activation IDR (retry if it does not come) and arm
    // the video-liveness watchdog.
    void ActivateVideo(std::int64_t nowUs, VideoLivenessWatchdog::Config watchdog = {3'000'000, 40, 1'000'000});
    // True when video fragments keep arriving but no complete frame reached the decoder for the window.
    [[nodiscard]] bool VideoStalled(std::int64_t nowUs) const;
    void SetRttUs(std::int64_t rttUs);
    void SetTargetFps(std::uint32_t fps);  // R8.1: StreamConfig.fps; scales the receive window and NACK timing

private:
    UdpMediaClient() = default;
    void Deliver(ReassemblyOutput& out, std::int64_t now);
    void RecvLoop(std::stop_token st);
    void Handle(Opened&& o, std::int64_t now);

    Callbacks callbacks_;
    std::unique_ptr<UdpSocket> socket_;
    sockaddr_storage host_{};
    std::unique_ptr<CryptoSession> crypto_;
    std::array<std::uint8_t, 16> probeNonce_{};
    std::atomic<bool> probeOk_{false};
    mutable std::mutex reasmMutex_;
    FrameReassembler reasm_;
    KeyframeRequestPolicy keyPolicy_;
    VideoLivenessWatchdog watchdog_;
    std::uint64_t videoFragments_ = 0;
    bool hostV2_ = false;
    std::atomic<std::int64_t> rttUs_{40'000};
    std::int64_t nextFeedbackUs_ = 0, lastNackSendUs_ = 0;
    std::uint64_t nackDatagramsSent_ = 0;
    std::vector<std::uint8_t> heldDatagram_;  // reorder impairment
    void SendControl(Channel ch, std::span<const std::uint8_t> plaintext);
    void Process(std::span<const std::uint8_t> datagram, std::int64_t now);
    std::atomic<std::uint64_t> sent_{0}, sentBytes_{0}, sendErrors_{0}, received_{0}, audio_{0};
    std::mutex stopMutex_;  // R5.4.4: idempotent, concurrent-safe Stop (same contract as UdpMediaServer)
    std::atomic<bool> stopped_{false};
    std::atomic<std::int64_t> lastRxUs_{0};
    Impairment impairment_;
    std::jthread thread_;
};

}  // namespace orbit::net::udp
