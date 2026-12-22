#include "network/ReliableUdpChannel.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "core/Clock.h"
#include "security/Crypto.h"

namespace orbit::net {
namespace {

constexpr std::uint8_t kMagic[4] = {'O', 'S', 'R', '1'};
constexpr std::size_t kHdr = 4 + 1 + 4 + 4 + 4 + 2;  // 19
constexpr std::size_t kTag = 16;

void Put32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 24);
    p[1] = static_cast<std::uint8_t>(v >> 16);
    p[2] = static_cast<std::uint8_t>(v >> 8);
    p[3] = static_cast<std::uint8_t>(v);
}
std::uint32_t Get32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) | (static_cast<std::uint32_t>(p[2]) << 8) | p[3];
}
bool SeqLess(std::uint32_t a, std::uint32_t b) { return static_cast<std::int32_t>(a - b) < 0; }

}  // namespace

ReliableUdpChannel::ReliableUdpChannel(DatagramIo& io, Ipv4Endpoint peer, const PunchNonce& nonce, PunchRole self, ReliableUdpConfig cfg,
                                       std::function<void(DatagramIo::Datagram&&)> foreign)
    : io_(io), peer_(peer), nonce_(nonce), self_(self), cfg_(cfg), foreign_(std::move(foreign)), rtoUs_(cfg.initialRtoUs), lastRxUs_(NowUs()) {
    thread_ = std::jthread([this](std::stop_token st) { Run(st); });
}

ReliableUdpChannel::~ReliableUdpChannel() {
    Shutdown();
    {
        std::unique_lock lock(mu_);  // let the last messages (e.g. Disconnect) drain, bounded
        cv_.wait_for(lock, std::chrono::milliseconds(500), [this] { return flushed_ || !failure_.empty(); });
    }
    thread_.request_stop();
    if (thread_.joinable()) thread_.join();
}

std::vector<std::uint8_t> ReliableUdpChannel::Encode(std::uint8_t type, std::uint32_t seq, std::span<const std::uint8_t> data) const {
    std::vector<std::uint8_t> p(kHdr + kTag + data.size());
    std::memcpy(p.data(), kMagic, 4);
    p[4] = static_cast<std::uint8_t>(type | (static_cast<std::uint8_t>(self_) << 7));
    Put32(&p[5], seq);
    Put32(&p[9], rcvNext_);
    std::uint32_t sack = 0;
    for (const auto& [s, _] : reorder_) {
        const std::uint32_t off = s - rcvNext_ - 1;
        if (off < 32) sack |= 1u << off;
    }
    Put32(&p[13], sack);
    p[17] = static_cast<std::uint8_t>(data.size() >> 8);
    p[18] = static_cast<std::uint8_t>(data.size());
    if (!data.empty()) std::memcpy(p.data() + kHdr + kTag, data.data(), data.size());
    // Tag over header + data (tag field excluded).
    std::vector<std::uint8_t> mac(p.begin(), p.begin() + kHdr);
    mac.insert(mac.end(), p.begin() + kHdr + kTag, p.end());
    if (auto h = security::HmacSha256(nonce_, mac)) std::memcpy(p.data() + kHdr, h->data(), kTag);
    return p;
}

void ReliableUdpChannel::SendRaw(std::uint8_t type, std::uint32_t seq, std::span<const std::uint8_t> data) {
    (void)io_.Send(peer_, Encode(type, seq, data), false);
    lastTxUs_ = NowUs();
}

void ReliableUdpChannel::Fail(std::string why) {
    if (failure_.empty()) failure_ = std::move(why);
    cv_.notify_all();
}

Status ReliableUdpChannel::SendAll(std::initializer_list<std::span<const std::uint8_t>> parts) {
    std::unique_lock lock(mu_);
    if (localShutdown_) return MakeError(ErrorCode::Closed, "reliable UDP: shut down locally");
    if (!failure_.empty()) return MakeError(ErrorCode::Closed, failure_);
    std::vector<std::uint8_t> cur;
    for (const auto& part : parts) {
        for (std::size_t i = 0; i < part.size();) {
            const std::size_t n = std::min(cfg_.maxSegment - cur.size(), part.size() - i);
            cur.insert(cur.end(), part.begin() + i, part.begin() + i + n);
            i += n;
            if (cur.size() == cfg_.maxSegment) pending_.push_back(std::exchange(cur, {}));
        }
    }
    if (!cur.empty()) pending_.push_back(std::move(cur));
    // Bounded: wait (backpressure) while the pending queue is far beyond the window.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (pending_.size() > cfg_.window * 4 && failure_.empty() && !localShutdown_) {
        if (cv_.wait_until(lock, until) == std::cv_status::timeout) return MakeError(ErrorCode::Timeout, "reliable UDP: send window stalled");
    }
    cv_.notify_all();
    return failure_.empty() ? Ok() : Status(MakeError(ErrorCode::Closed, failure_));
}

Result<std::size_t> ReliableUdpChannel::Receive(std::span<std::uint8_t> buffer, std::uint32_t timeoutMs) {
    std::unique_lock lock(mu_);
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (inbox_.empty()) {
        if (localShutdown_) return MakeError(ErrorCode::Closed, "reliable UDP: shut down locally");
        if (peerFin_) return MakeError(ErrorCode::Closed, "peer closed the connection");
        if (!failure_.empty()) return MakeError(ErrorCode::Closed, failure_);
        if (cv_.wait_until(lock, until) == std::cv_status::timeout && inbox_.empty()) {
            return MakeError(ErrorCode::Timeout, "receive timeout");
        }
    }
    const std::size_t n = std::min(buffer.size(), inbox_.size());
    std::copy_n(inbox_.begin(), n, buffer.begin());
    inbox_.erase(inbox_.begin(), inbox_.begin() + static_cast<std::ptrdiff_t>(n));
    return n;
}

void ReliableUdpChannel::Shutdown() noexcept {
    std::lock_guard lock(mu_);
    if (localShutdown_) return;
    localShutdown_ = true;  // FIN goes out from Run() once every queued byte is acknowledged (never overtakes data)
    cv_.notify_all();
}

ReliableUdpStats ReliableUdpChannel::Stats() const {
    std::lock_guard lock(mu_);
    auto s = stats_;
    s.srttMs = srttUs_ / 1000.0;
    return s;
}

void ReliableUdpChannel::OnDatagram(DatagramIo::Datagram&& d) {
    const auto& b = d.bytes;
    if (b.size() < kHdr + kTag || std::memcmp(b.data(), kMagic, 4) != 0) {
        if (foreign_) foreign_(std::move(d));
        return;
    }
    std::lock_guard lock(mu_);
    const std::size_t len = (static_cast<std::size_t>(b[17]) << 8) | b[18];
    const std::uint8_t type = b[4] & 0x7F, role = b[4] >> 7;
    std::vector<std::uint8_t> mac(b.begin(), b.begin() + kHdr);
    mac.insert(mac.end(), b.begin() + kHdr + kTag, b.end());
    const auto h = security::HmacSha256(nonce_, mac);
    std::uint8_t diff = 0;
    for (std::size_t i = 0; h && i < kTag; ++i) diff |= static_cast<std::uint8_t>((*h)[i] ^ b[kHdr + i]);
    if (!h || diff != 0 || b.size() != kHdr + kTag + len || role == static_cast<std::uint8_t>(self_) || !(d.from == peer_) ||
        type < kData || type > kFin || len > cfg_.maxSegment) {
        ++stats_.rejected;
        return;
    }
    lastRxUs_ = NowUs();
    const std::uint32_t seq = Get32(&b[5]), ack = Get32(&b[9]), sack = Get32(&b[13]);
    // Acknowledgements (cumulative + selective). RTT samples only from first transmissions (Karn).
    const std::int64_t now = NowUs();
    for (auto it = unacked_.begin(); it != unacked_.end();) {
        const std::uint32_t s = it->first;
        const bool acked = SeqLess(s, ack) || (static_cast<std::uint32_t>(s - ack - 1) < 32 && (sack >> (s - ack - 1) & 1u));
        if (!acked) {
            ++it;
            continue;
        }
        if (it->second.sends == 1) {
            const double sample = static_cast<double>(now - it->second.lastSentUs);
            if (srttUs_ == 0) {
                srttUs_ = sample;
                rttvarUs_ = sample / 2;
            } else {
                rttvarUs_ = 0.75 * rttvarUs_ + 0.25 * std::abs(srttUs_ - sample);
                srttUs_ = 0.875 * srttUs_ + 0.125 * sample;
            }
            rtoUs_ = std::clamp(static_cast<std::int64_t>(srttUs_ + 4 * rttvarUs_), cfg_.minRtoUs, cfg_.maxRtoUs);
        }
        it = unacked_.erase(it);
    }
    if (SeqLess(sndUna_, ack)) sndUna_ = ack;
    if (type == kFin) {
        peerFin_ = true;
    } else if (type == kData) {
        ++stats_.segmentsReceived;
        if (SeqLess(seq, rcvNext_) || reorder_.contains(seq)) {
            ++stats_.duplicates;
        } else if (static_cast<std::uint32_t>(seq - rcvNext_) < cfg_.window) {
            if (seq != rcvNext_) ++stats_.outOfOrder;
            reorder_.emplace(seq, std::vector<std::uint8_t>(b.begin() + kHdr + kTag, b.end()));
            for (auto it = reorder_.find(rcvNext_); it != reorder_.end(); it = reorder_.find(rcvNext_)) {
                inbox_.insert(inbox_.end(), it->second.begin(), it->second.end());
                reorder_.erase(it);
                ++rcvNext_;
            }
        }
        SendRaw(kAck, 0, {});  // every data segment is acknowledged at once (control traffic is light)
    }
    cv_.notify_all();
}

void ReliableUdpChannel::Run(std::stop_token st) {
    while (!st.stop_requested()) {
        if (auto d = io_.Recv(2)) OnDatagram(std::move(*d));
        std::lock_guard lock(mu_);
        if (localShutdown_ && ((unacked_.empty() && pending_.empty()) || !failure_.empty())) {
            for (int i = 0; i < 3; ++i) SendRaw(kFin, 0, {});  // best effort; the peer also has its idle timeout
            flushed_ = true;
            cv_.notify_all();
            break;
        }
        const std::int64_t now = NowUs();
        // Move pending segments into the window.
        while (!pending_.empty() && unacked_.size() < cfg_.window && failure_.empty()) {
            const std::uint32_t seq = nextSeq_++;
            auto& o = unacked_[seq];
            o.data = std::move(pending_.front());
            pending_.pop_front();
            o.lastSentUs = now;
            o.sends = 1;
            ++stats_.segmentsSent;
            SendRaw(kData, seq, o.data);
            cv_.notify_all();
        }
        // Retransmit on timeout (exponential backoff per segment).
        for (auto& [seq, o] : unacked_) {
            const std::int64_t rto = std::min(cfg_.maxRtoUs, rtoUs_ << std::min(o.sends - 1, 4));
            if (now - o.lastSentUs < rto) continue;
            if (o.sends > cfg_.maxRetransmits) {
                Fail("reliable UDP: peer stopped acknowledging");
                break;
            }
            ++o.sends;
            o.lastSentUs = now;
            ++stats_.retransmits;
            SendRaw(kData, seq, o.data);
        }
        if (now - lastTxUs_ > cfg_.keepaliveUs) SendRaw(kAck, 0, {});
        if (now - lastRxUs_ > cfg_.idleTimeoutUs) Fail("reliable UDP: no data from the peer (idle timeout)");
        if (!failure_.empty()) break;
    }
}

}  // namespace orbit::net
