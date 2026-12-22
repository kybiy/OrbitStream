#include "network/UdpTransport.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstring>
#include <format>

#include "core/Clock.h"
#include "core/Log.h"
#include "security/Crypto.h"

#ifndef NT_SUCCESS
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#endif

namespace orbit::net::udp {
namespace {

void PutU16(std::uint8_t* p, std::uint16_t v) { std::memcpy(p, &v, 2); }
void PutU32(std::uint8_t* p, std::uint32_t v) { std::memcpy(p, &v, 4); }
void PutU64(std::uint8_t* p, std::uint64_t v) { std::memcpy(p, &v, 8); }
std::uint16_t GetU16(const std::uint8_t* p) { std::uint16_t v; std::memcpy(&v, p, 2); return v; }
std::uint32_t GetU32(const std::uint8_t* p) { std::uint32_t v; std::memcpy(&v, p, 4); return v; }
std::uint64_t GetU64(const std::uint8_t* p) { std::uint64_t v; std::memcpy(&v, p, 8); return v; }

std::array<std::uint8_t, 12> MakeNonce(Direction d, std::uint64_t seq) {
    std::array<std::uint8_t, 12> n{};
    n[0] = static_cast<std::uint8_t>(d);
    PutU64(n.data() + 4, seq);
    return n;
}

Direction Peer(Direction d) { return d == Direction::HostToClient ? Direction::ClientToHost : Direction::HostToClient; }

std::unexpected<Error> CngError(const char* what, NTSTATUS st) {
    return MakeError(ErrorCode::Internal, std::format("{} failed (NTSTATUS 0x{:08X})", what, static_cast<unsigned long>(st)),
                     static_cast<long>(st));
}

constexpr std::int64_t kProbeIntervalUs = 100'000;

}  // namespace

bool IsKnownChannel(std::uint8_t c) noexcept { return c >= 1 && c <= 9; }

// ---- GcmCipher -------------------------------------------------------------------------------
Result<std::unique_ptr<GcmCipher>> GcmCipher::Create(std::span<const std::uint8_t> key) {
    if (key.size() != kKeySize) return MakeError(ErrorCode::InvalidArgument, "AES-256-GCM key must be 32 bytes");
    std::unique_ptr<GcmCipher> c(new GcmCipher());
    BCRYPT_ALG_HANDLE alg = nullptr;
    NTSTATUS st = ::BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0);
    if (!NT_SUCCESS(st)) return CngError("BCryptOpenAlgorithmProvider(AES)", st);
    c->alg_ = alg;
    st = ::BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                             sizeof(BCRYPT_CHAIN_MODE_GCM), 0);
    if (!NT_SUCCESS(st)) return CngError("BCryptSetProperty(GCM)", st);
    DWORD objLen = 0, got = 0;
    st = ::BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &got, 0);
    if (!NT_SUCCESS(st)) return CngError("BCryptGetProperty(OBJECT_LENGTH)", st);
    c->keyObject_.resize(objLen);
    BCRYPT_KEY_HANDLE k = nullptr;
    st = ::BCryptGenerateSymmetricKey(alg, &k, c->keyObject_.data(), objLen, const_cast<PUCHAR>(key.data()),
                                      static_cast<ULONG>(key.size()), 0);
    if (!NT_SUCCESS(st)) return CngError("BCryptGenerateSymmetricKey", st);
    c->key_ = k;
    return c;
}

GcmCipher::~GcmCipher() {
    if (key_) ::BCryptDestroyKey(static_cast<BCRYPT_KEY_HANDLE>(key_));
    if (alg_) ::BCryptCloseAlgorithmProvider(static_cast<BCRYPT_ALG_HANDLE>(alg_), 0);
    if (!keyObject_.empty()) security::SecureZero(keyObject_.data(), keyObject_.size());
}

Status GcmCipher::Seal(std::span<const std::uint8_t, 12> nonce, std::span<const std::uint8_t> aad,
                       std::span<const std::uint8_t> plaintext, std::vector<std::uint8_t>& out) {
    std::array<std::uint8_t, kTagSize> tag{};
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = const_cast<PUCHAR>(nonce.data());
    info.cbNonce = 12;
    info.pbAuthData = const_cast<PUCHAR>(aad.data());
    info.cbAuthData = static_cast<ULONG>(aad.size());
    info.pbTag = tag.data();
    info.cbTag = static_cast<ULONG>(tag.size());
    const std::size_t base = out.size();
    out.resize(base + plaintext.size());
    ULONG written = 0;
    std::lock_guard lock(mutex_);
    const NTSTATUS st = ::BCryptEncrypt(static_cast<BCRYPT_KEY_HANDLE>(key_), const_cast<PUCHAR>(plaintext.data()),
                                        static_cast<ULONG>(plaintext.size()), &info, nullptr, 0,
                                        plaintext.empty() ? nullptr : out.data() + base, static_cast<ULONG>(plaintext.size()),
                                        &written, 0);
    if (!NT_SUCCESS(st)) {
        out.resize(base);
        return CngError("BCryptEncrypt(GCM)", st);
    }
    out.insert(out.end(), tag.begin(), tag.end());
    return Ok();
}

Status GcmCipher::Open(std::span<const std::uint8_t, 12> nonce, std::span<const std::uint8_t> aad,
                       std::span<const std::uint8_t> in, std::vector<std::uint8_t>& plaintext) {
    if (in.size() < kTagSize) return MakeError(ErrorCode::AuthFailed, "ciphertext shorter than the GCM tag");
    const std::size_t ctLen = in.size() - kTagSize;
    std::array<std::uint8_t, kTagSize> tag{};
    std::memcpy(tag.data(), in.data() + ctLen, kTagSize);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = const_cast<PUCHAR>(nonce.data());
    info.cbNonce = 12;
    info.pbAuthData = const_cast<PUCHAR>(aad.data());
    info.cbAuthData = static_cast<ULONG>(aad.size());
    info.pbTag = tag.data();
    info.cbTag = static_cast<ULONG>(tag.size());
    plaintext.resize(ctLen);
    ULONG written = 0;
    std::lock_guard lock(mutex_);
    const NTSTATUS st = ::BCryptDecrypt(static_cast<BCRYPT_KEY_HANDLE>(key_), const_cast<PUCHAR>(in.data()),
                                        static_cast<ULONG>(ctLen), &info, nullptr, 0, ctLen ? plaintext.data() : nullptr,
                                        static_cast<ULONG>(ctLen), &written, 0);
    if (!NT_SUCCESS(st)) {
        if (!plaintext.empty()) security::SecureZero(plaintext.data(), plaintext.size());
        plaintext.clear();
        return MakeError(ErrorCode::AuthFailed, "GCM authentication failed", static_cast<long>(st));
    }
    return Ok();
}

// ---- ReplayWindow ----------------------------------------------------------------------------
ReplayVerdict ReplayWindow::Check(std::uint64_t seq) const noexcept {
    if (seq == 0) return ReplayVerdict::TooOld;  // sequence numbers start at 1
    if (seq > highest_) return ReplayVerdict::Fresh;
    const std::uint64_t off = highest_ - seq;
    if (off >= kReplayWindow) return ReplayVerdict::TooOld;
    return (bits_[off / 64] >> (off % 64)) & 1u ? ReplayVerdict::Duplicate : ReplayVerdict::Fresh;
}

void ReplayWindow::Commit(std::uint64_t seq) noexcept {
    if (seq > highest_) {
        const std::uint64_t shift = seq - highest_;
        if (shift >= kReplayWindow) {
            bits_.fill(0);
        } else {
            // shift the 128-bit bitmap left by `shift` (bit i -> bit i+shift)
            for (std::uint64_t s = 0; s < shift; ++s) {
                bits_[1] = (bits_[1] << 1) | (bits_[0] >> 63);
                bits_[0] <<= 1;
            }
        }
        highest_ = seq;
        bits_[0] |= 1u;
        return;
    }
    const std::uint64_t off = highest_ - seq;
    if (off < kReplayWindow) bits_[off / 64] |= (std::uint64_t{1} << (off % 64));
}

// ---- header ----------------------------------------------------------------------------------
std::array<std::uint8_t, kHeaderSize> EncodePacketHeader(const PacketHeader& h) {
    std::array<std::uint8_t, kHeaderSize> b{};
    PutU32(b.data(), kMagic);
    PutU32(b.data() + 4, h.sessionId);
    b[8] = static_cast<std::uint8_t>(h.channel);
    b[9] = static_cast<std::uint8_t>(h.direction);
    PutU16(b.data() + 10, 0);
    PutU64(b.data() + 12, h.seq);
    return b;
}

Result<PacketHeader> DecodePacketHeader(std::span<const std::uint8_t> d) {
    if (d.size() < kHeaderSize + kTagSize || d.size() > kMaxDirectDatagram) return MakeError(ErrorCode::ProtocolError, "bad datagram size");
    if (GetU32(d.data()) != kMagic) return MakeError(ErrorCode::ProtocolError, "bad magic");
    if (!IsKnownChannel(d[8])) return MakeError(ErrorCode::ProtocolError, "unknown channel");
    if (d[9] != 1 && d[9] != 2) return MakeError(ErrorCode::ProtocolError, "bad direction");
    if (GetU16(d.data() + 10) != 0) return MakeError(ErrorCode::ProtocolError, "reserved bits set");
    PacketHeader h;
    h.sessionId = GetU32(d.data() + 4);
    h.channel = static_cast<Channel>(d[8]);
    h.direction = static_cast<Direction>(d[9]);
    h.seq = GetU64(d.data() + 12);
    return h;
}

// ---- CryptoSession ---------------------------------------------------------------------------
Result<std::unique_ptr<CryptoSession>> CryptoSession::Create(const Key& key, std::uint32_t sessionId, Direction self) {
    std::unique_ptr<CryptoSession> s(new CryptoSession());
    auto a = GcmCipher::Create(key);
    if (!a) return std::unexpected(a.error());
    auto b = GcmCipher::Create(key);
    if (!b) return std::unexpected(b.error());
    s->sealCipher_ = std::move(*a);
    s->openCipher_ = std::move(*b);
    s->sessionId_ = sessionId;
    s->self_ = self;
    return s;
}

Result<std::vector<std::uint8_t>> CryptoSession::Seal(Channel channel, std::span<const std::uint8_t> plaintext) {
    if (plaintext.size() > kMaxDirectPlaintext) return MakeError(ErrorCode::InvalidArgument, "UDP plaintext exceeds the MTU budget");
    const std::uint64_t seq = nextSeq_.fetch_add(1);
    const auto hdr = EncodePacketHeader(PacketHeader{sessionId_, channel, self_, seq});
    std::vector<std::uint8_t> out;
    out.reserve(kHeaderSize + plaintext.size() + kTagSize);
    out.insert(out.end(), hdr.begin(), hdr.end());
    const auto nonce = MakeNonce(self_, seq);
    if (auto st = sealCipher_->Seal(nonce, hdr, plaintext, out); !st) return std::unexpected(st.error());
    ++sealed_;
    return out;
}

std::optional<Opened> CryptoSession::Open(std::span<const std::uint8_t> d, OpenError& error) {
    error = OpenError::None;
    std::lock_guard lock(rxMutex_);
    auto h = DecodePacketHeader(d);
    if (!h) {
        ++counters_.malformed;
        error = OpenError::Malformed;
        return std::nullopt;
    }
    if (h->sessionId != sessionId_) {
        ++counters_.wrongSession;
        error = OpenError::WrongSession;
        return std::nullopt;
    }
    if (h->direction != Peer(self_)) {
        ++counters_.malformed;  // our own packets reflected back, or a confused peer
        error = OpenError::WrongDirection;
        return std::nullopt;
    }
    const auto verdict = window_.Check(h->seq);  // cheap reject before decrypting
    if (verdict != ReplayVerdict::Fresh) {
        ++counters_.replayRejects;
        error = verdict == ReplayVerdict::Duplicate ? OpenError::Duplicate : OpenError::TooOld;
        return std::nullopt;
    }
    Opened o;
    o.header = *h;
    const auto nonce = MakeNonce(h->direction, h->seq);
    if (auto st = openCipher_->Open(nonce, d.first(kHeaderSize), d.subspan(kHeaderSize), o.plaintext); !st) {
        ++counters_.authFailures;
        error = OpenError::AuthFailed;
        return std::nullopt;
    }
    window_.Commit(h->seq);  // only authenticated packets move the window
    ++counters_.opened;
    counters_.highestPeerSeq = window_.Highest();
    return o;
}

CryptoSession::Counters CryptoSession::Stats() const {
    std::lock_guard lock(rxMutex_);
    Counters c = counters_;
    c.sealed = sealed_.load();
    return c;
}

// ---- fragmentation ---------------------------------------------------------------------------
Result<std::vector<std::vector<std::uint8_t>>> FragmentVideo(std::uint32_t frameId, bool keyframe,
                                                           std::span<const std::uint8_t> header,
                                                           std::span<const std::uint8_t> bitstream, std::size_t maxFragData) {
    const std::size_t total = header.size() + bitstream.size();
    if (total == 0 || total > kMaxVideoPayload) return MakeError(ErrorCode::InvalidArgument, "video frame size out of range");
    if (maxFragData == 0 || maxFragData > kMaxDirectVideoFragData) maxFragData = kMaxVideoFragData;
    const std::size_t count = (total + maxFragData - 1) / maxFragData;
    if (count > 0xFFFF) return MakeError(ErrorCode::InvalidArgument, "too many fragments");
    std::vector<std::vector<std::uint8_t>> out;
    out.reserve(count);
    std::size_t pos = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t n = std::min(maxFragData, total - pos);
        std::vector<std::uint8_t> f(kVideoFragHeader + n);
        PutU32(f.data(), frameId);
        PutU16(f.data() + 4, static_cast<std::uint16_t>(i));
        PutU16(f.data() + 6, static_cast<std::uint16_t>(count));
        f[8] = keyframe ? kFragFlagKeyframe : 0;
        // copy [pos, pos+n) of the logical concatenation header||bitstream
        std::size_t w = 0;
        if (pos < header.size()) {
            const std::size_t h = std::min(n, header.size() - pos);
            std::memcpy(f.data() + kVideoFragHeader, header.data() + pos, h);
            w = h;
        }
        if (w < n) {
            const std::size_t bOff = pos + w - header.size();
            std::memcpy(f.data() + kVideoFragHeader + w, bitstream.data() + bOff, n - w);
        }
        pos += n;
        out.push_back(std::move(f));
    }
    return out;
}

// ---- R5.4 FEC ----------------------------------------------------------------------------------
std::uint8_t ChooseParityCount(std::size_t n, double lossPct, bool keyframe) noexcept {
    if (n == 0) return 0;
    auto ceilDiv = [](std::size_t a, std::size_t b) { return (a + b - 1) / b; };
    std::size_t p = 0;
    if (lossPct < 0.1) p = keyframe ? ceilDiv(n, 24) : (n >= 32 ? ceilDiv(n, 32) : 0);
    else if (lossPct < 0.75) p = n >= 4 ? ceilDiv(n, 16) : (lossPct >= 0.25 ? 1 : 0);
    else if (lossPct < 1.5) p = ceilDiv(n, 10);
    else if (lossPct < 2.5) p = ceilDiv(n, 8);
    else p = ceilDiv(n, 6);
    const std::size_t cap = std::max<std::size_t>(1, n / 4);  // <= 25 % overhead (1 parity for tiny frames)
    p = std::min({p, cap, kMaxParityPerFrame, n});
    return static_cast<std::uint8_t>(p);
}

std::vector<std::vector<std::uint8_t>> BuildParity(const std::vector<std::vector<std::uint8_t>>& data, std::uint8_t parityCount) {
    std::vector<std::vector<std::uint8_t>> out;
    if (parityCount == 0 || data.empty()) return out;
    const std::uint32_t frameId = GetU32(data[0].data());
    const std::uint16_t count = static_cast<std::uint16_t>(data.size());
    const std::uint8_t flags = data[0][8] & kFragFlagKeyframe;
    out.resize(parityCount);
    for (std::size_t j = 0; j < parityCount; ++j) {
        std::size_t len = 0;
        for (std::size_t i = j; i < data.size(); i += parityCount) len = std::max(len, data[i].size() - kVideoFragHeader);
        auto& p = out[j];
        p.assign(kParityHeader + len, 0);
        PutU32(p.data(), frameId);
        PutU16(p.data() + 4, count);
        p[6] = static_cast<std::uint8_t>(j);
        p[7] = parityCount;
        p[8] = flags;
        std::uint16_t lenXor = 0;
        for (std::size_t i = j; i < data.size(); i += parityCount) {
            const auto* d = data[i].data() + kVideoFragHeader;
            const std::size_t dl = data[i].size() - kVideoFragHeader;
            lenXor ^= static_cast<std::uint16_t>(dl);
            for (std::size_t k = 0; k < dl; ++k) p[kParityHeader + k] ^= d[k];
        }
        PutU16(p.data() + 9, lenXor);
    }
    return out;
}

// ---- R5.4 NACK / feedback wire format ----------------------------------------------------------
std::vector<std::vector<std::uint8_t>> EncodeNacks(const std::vector<NackEntry>& entries) {
    std::vector<std::vector<std::uint8_t>> out;
    std::vector<std::uint8_t> cur;
    std::uint8_t n = 0;
    auto flush = [&] {
        if (n == 0) return;
        cur[1] = n;
        out.push_back(std::move(cur));
        cur.clear();
        n = 0;
    };
    for (const auto& e : entries) {
        const std::size_t cnt = std::min(e.indices.size(), kMaxNackIndicesPerEntry);
        const std::size_t need = 6 + 2 * cnt;
        if (!cur.empty() && (cur.size() + need > kMaxPlaintext || n == 255)) flush();
        if (cur.empty()) cur = {1, 0};
        std::uint8_t hdr[6];
        PutU32(hdr, e.frameId);
        hdr[4] = e.wholeFrame ? 1 : 0;
        hdr[5] = static_cast<std::uint8_t>(cnt);
        cur.insert(cur.end(), hdr, hdr + 6);
        for (std::size_t i = 0; i < cnt; ++i) {
            std::uint8_t b[2];
            PutU16(b, e.indices[i]);
            cur.insert(cur.end(), b, b + 2);
        }
        ++n;
    }
    flush();
    return out;
}

Result<std::vector<NackEntry>> DecodeNack(std::span<const std::uint8_t> p) {
    if (p.size() < 2 || p[0] != 1 || p[1] == 0) return MakeError(ErrorCode::ProtocolError, "bad NACK header");
    std::vector<NackEntry> out;
    std::size_t pos = 2;
    for (std::uint8_t k = 0; k < p[1]; ++k) {
        if (pos + 6 > p.size()) return MakeError(ErrorCode::ProtocolError, "truncated NACK entry");
        NackEntry e;
        e.frameId = GetU32(p.data() + pos);
        const std::uint8_t flags = p[pos + 4];
        const std::uint8_t cnt = p[pos + 5];
        if ((flags & ~1u) != 0 || cnt > kMaxNackIndicesPerEntry || ((flags & 1u) != 0) != (cnt == 0)) {
            return MakeError(ErrorCode::ProtocolError, "bad NACK entry");
        }
        e.wholeFrame = (flags & 1u) != 0;
        pos += 6;
        if (pos + 2u * cnt > p.size()) return MakeError(ErrorCode::ProtocolError, "truncated NACK indices");
        for (std::uint8_t i = 0; i < cnt; ++i) e.indices.push_back(GetU16(p.data() + pos + 2u * i));
        pos += 2u * cnt;
        out.push_back(std::move(e));
    }
    if (pos != p.size()) return MakeError(ErrorCode::ProtocolError, "trailing NACK bytes");
    return out;
}

std::vector<std::uint8_t> EncodeFeedback(const UdpFeedback& f) {
    std::vector<std::uint8_t> b(1 + 6 * 8 + 4);
    b[0] = 1;
    std::uint8_t* q = b.data() + 1;
    for (std::uint64_t v : {f.datagramsReceived, f.lostDatagrams, f.framesDelivered, f.framesIncomplete, f.fecRecovered,
                            f.nackRecoveredFragments}) {
        PutU64(q, v);
        q += 8;
    }
    PutU32(q, f.rttUs);
    return b;
}

Result<UdpFeedback> DecodeFeedback(std::span<const std::uint8_t> p) {
    if (p.size() != 1 + 6 * 8 + 4 || p[0] != 1) return MakeError(ErrorCode::ProtocolError, "bad UDP feedback");
    UdpFeedback f;
    const std::uint8_t* q = p.data() + 1;
    for (std::uint64_t* v : {&f.datagramsReceived, &f.lostDatagrams, &f.framesDelivered, &f.framesIncomplete, &f.fecRecovered,
                             &f.nackRecoveredFragments}) {
        *v = GetU64(q);
        q += 8;
    }
    f.rttUs = GetU32(q);
    return f;
}

// ---- R5.4 RetransmitBuffer -----------------------------------------------------------------------
void RetransmitBuffer::Store(std::uint32_t frameId, const std::vector<std::vector<std::uint8_t>>& frags, std::int64_t nowUs) {
    Prune(nowUs);
    Held h;
    h.sentUs = nowUs;
    h.frags = frags;
    h.lastResendUs.assign(frags.size(), INT64_MIN / 2);
    for (const auto& f : frags) h.bytes += f.size();
    if (h.bytes > limits_.maxBytes) return;  // a single absurd frame is simply not retransmittable
    bytes_ += h.bytes;
    frames_[frameId] = std::move(h);
    while (!frames_.empty() && (frames_.size() > limits_.maxFrames || bytes_ > limits_.maxBytes)) {
        bytes_ -= frames_.begin()->second.bytes;
        frames_.erase(frames_.begin());
    }
}

void RetransmitBuffer::Prune(std::int64_t nowUs) {
    while (!frames_.empty() && nowUs - frames_.begin()->second.sentUs > limits_.maxAgeUs) {
        bytes_ -= frames_.begin()->second.bytes;
        frames_.erase(frames_.begin());
    }
}

std::vector<std::vector<std::uint8_t>> RetransmitBuffer::Lookup(const NackEntry& e, std::int64_t nowUs, std::int64_t minResendGapUs,
                                                                std::uint64_t& missing) {
    Prune(nowUs);
    std::vector<std::vector<std::uint8_t>> out;
    auto it = frames_.find(e.frameId);
    if (it == frames_.end()) {
        missing += e.wholeFrame ? 1 : e.indices.size();
        return out;
    }
    Held& h = it->second;
    auto take = [&](std::size_t i) {
        if (nowUs - h.lastResendUs[i] < minResendGapUs) return;
        h.lastResendUs[i] = nowUs;
        out.push_back(h.frags[i]);
    };
    if (e.wholeFrame) {
        if (h.frags.size() <= 64) {
            for (std::size_t i = 0; i < h.frags.size(); ++i) take(i);
        } else {
            ++missing;  // a whole lost IDR is cheaper to re-encode than to resend
        }
        return out;
    }
    for (auto idx : e.indices) {
        if (idx < h.frags.size()) take(idx);
        else ++missing;
    }
    return out;
}

// ---- FrameReassembler ------------------------------------------------------------------------
ReassemblyLimits LimitsForFps(const ReassemblyLimits& base, std::uint32_t fps, std::int64_t rttUs) noexcept {
    if (fps < 90) return base;
    ReassemblyLimits l = base;
    const std::int64_t t = 1'000'000 / static_cast<std::int64_t>(std::min<std::uint32_t>(fps, 240));
    const std::int64_t need = 3 * std::max<std::int64_t>(0, rttUs) / 2 + 30'000;  // first NACK + one round trip + margin
    const std::int64_t slots = std::clamp<std::int64_t>((need + t - 1) / t + 2, 16, 32);
    l.maxFramesInFlight = std::max<std::size_t>(base.maxFramesInFlight, static_cast<std::size_t>(slots));
    const std::int64_t window = (static_cast<std::int64_t>(l.maxFramesInFlight) - 2) * t;
    l.reorderWaitUs = std::min(base.reorderWaitUs, 2 * t);
    l.nackDelayUs = std::min(base.nackDelayUs, t / 2);
    l.nackDeadlineUs = std::min(base.nackDeadlineUs, window);
    l.maxAgeUs = std::min(base.maxAgeUs, window + t);
    return l;
}

void FrameReassembler::Reset() {
    pending_.clear();
    absent_.clear();
    nextId_.reset();
    bufferedBytes_ = 0;
    broken_ = limits_.startAwaitingKeyframe;
}

FrameReassembler::Partial* FrameReassembler::Slot(std::uint32_t id, std::uint16_t count, bool keyframe, std::int64_t nowUs) {
    if (!nextId_) nextId_ = id;
    if (static_cast<std::int32_t>(id - *nextId_) < 0) {  // older than what we already delivered or gave up on
        ++counters_.late;
        return nullptr;
    }
    if (static_cast<std::uint32_t>(id - *nextId_) > 0x10000u) {  // absurd jump: treat as malformed
        ++counters_.malformed;
        return nullptr;
    }
    auto [it, inserted] = pending_.try_emplace(id);
    Partial& p = it->second;
    if (inserted) {
        p.count = count;
        p.keyframe = keyframe;
        p.parts.resize(count);
        p.firstUs = nowUs;
        absent_.erase(id);
    } else if (p.count != count || p.keyframe != keyframe) {
        ++counters_.malformed;  // inconsistent metadata for the same frame: never trust it
        return nullptr;
    }
    p.lastArrivalUs = nowUs;
    return &p;
}

void FrameReassembler::StoreFragment(Partial& p, std::uint16_t idx, std::span<const std::uint8_t> data, std::int64_t nowUs) {
    p.parts[idx].assign(data.begin(), data.end());
    p.bytes += data.size();
    bufferedBytes_ += data.size();
    ++p.received;
    if (p.Complete()) {
        p.completedUs = nowUs;
        ++counters_.completed;
        if (p.nackAttempts > 0) ++counters_.nackRecoveredFrames;
    }
}

void FrameReassembler::TryRecover(Partial& p, std::size_t group, std::int64_t nowUs) {
    if (p.Complete() || p.parityCount == 0 || group >= p.parity.size() || p.parity[group].empty()) return;
    std::size_t missingIdx = SIZE_MAX, missingCount = 0;
    std::size_t common = 0;  // every fragment but the last has the same (maximum) size
    for (std::size_t i = 0; i < p.parts.size(); ++i) {
        if (!p.parts[i].empty()) common = std::max(common, p.parts[i].size());
    }
    for (std::size_t i = group; i < p.parts.size(); i += p.parityCount) {
        if (p.parts[i].empty()) {
            missingIdx = i;
            ++missingCount;
        }
    }
    if (missingCount != 1) return;  // nothing to do, or beyond this group's parity budget
    const auto& par = p.parity[group];
    std::uint16_t len = p.parityLenXor[group];
    std::vector<std::uint8_t> rec(par.begin(), par.end());
    for (std::size_t i = group; i < p.parts.size(); i += p.parityCount) {
        if (i == missingIdx) continue;
        const auto& d = p.parts[i];
        len ^= static_cast<std::uint16_t>(d.size());
        for (std::size_t k = 0; k < d.size() && k < rec.size(); ++k) rec[k] ^= d[k];
    }
    // Sanity (the datagrams are authenticated, so this only catches a buggy sender): the recovered length must
    // fit the parity, and only the last fragment of a frame may be shorter than the others.
    const bool last = missingIdx + 1 == p.parts.size();
    if (len == 0 || len > rec.size() || len > kMaxDirectVideoFragData || (common != 0 && (last ? len > common : len != common)) ||
        p.bytes + len > limits_.maxFrameBytes) {
        ++counters_.fecRejected;
        return;
    }
    rec.resize(len);
    ++counters_.fecRecovered;
    StoreFragment(p, static_cast<std::uint16_t>(missingIdx), rec, nowUs);
}

void FrameReassembler::Add(std::span<const std::uint8_t> f, std::int64_t nowUs, ReassemblyOutput& out) {
    if (f.size() <= kVideoFragHeader) {
        ++counters_.malformed;
        return;
    }
    const std::uint32_t id = GetU32(f.data());
    const std::uint16_t idx = GetU16(f.data() + 4);
    const std::uint16_t count = GetU16(f.data() + 6);
    const std::uint8_t flags = f[8];
    if (count == 0 || idx >= count || (flags & ~kFragFlagKeyframe) != 0 || f.size() - kVideoFragHeader > kMaxDirectVideoFragData) {
        ++counters_.malformed;
        return;
    }
    Partial* p = Slot(id, count, (flags & kFragFlagKeyframe) != 0, nowUs);
    if (!p) return;
    if (!p->parts[idx].empty()) {
        ++counters_.duplicateFragments;
        return;
    }
    const std::size_t dataLen = f.size() - kVideoFragHeader;
    if (p->bytes + dataLen > limits_.maxFrameBytes) {
        ++counters_.malformed;
        return;
    }
    if (idx < p->nacked.size() && p->nacked[idx]) ++counters_.nackRecoveredFragments;
    StoreFragment(*p, idx, f.subspan(kVideoFragHeader), nowUs);
    if (p->parityCount) TryRecover(*p, idx % p->parityCount, nowUs);
    Drain(nowUs, out);
}

void FrameReassembler::AddParity(std::span<const std::uint8_t> f, std::int64_t nowUs, ReassemblyOutput& out) {
    if (f.size() <= kParityHeader || f.size() - kParityHeader > kMaxDirectVideoFragData) {
        ++counters_.malformed;
        return;
    }
    const std::uint32_t id = GetU32(f.data());
    const std::uint16_t count = GetU16(f.data() + 4);
    const std::uint8_t j = f[6];
    const std::uint8_t pc = f[7];
    const std::uint8_t flags = f[8];
    if (count == 0 || pc == 0 || pc > kMaxParityPerFrame || pc > count || j >= pc || (flags & ~kFragFlagKeyframe) != 0) {
        ++counters_.malformed;
        return;
    }
    Partial* p = Slot(id, count, (flags & kFragFlagKeyframe) != 0, nowUs);
    if (!p) return;
    if (p->parityCount == 0) {
        p->parityCount = pc;
        p->parity.resize(pc);
        p->parityLenXor.assign(pc, 0);
    } else if (p->parityCount != pc) {
        ++counters_.malformed;
        return;
    }
    if (!p->parity[j].empty()) {
        ++counters_.duplicateFragments;
        return;
    }
    ++counters_.parityReceived;
    p->parity[j].assign(f.begin() + kParityHeader, f.end());
    p->parityLenXor[j] = GetU16(f.data() + 9);
    p->parityBytes += p->parity[j].size();
    bufferedBytes_ += p->parity[j].size();
    TryRecover(*p, j, nowUs);
    Drain(nowUs, out);
}

void FrameReassembler::Poll(std::int64_t nowUs, ReassemblyOutput& out) { Drain(nowUs, out); }

std::int64_t FrameReassembler::RecoveryWaitUs() const noexcept {
    if (!limits_.nackEnabled) return limits_.reorderWaitUs;
    if (fps_ >= 90) return std::clamp<std::int64_t>(5 * rttUs_ / 2 + 20'000, std::min<std::int64_t>(30'000, limits_.nackDeadlineUs), limits_.nackDeadlineUs);
    return std::clamp<std::int64_t>(5 * rttUs_ / 2 + 30'000, 40'000, limits_.nackDeadlineUs);
}

std::vector<NackEntry> FrameReassembler::CollectNacks(std::int64_t nowUs) {
    std::vector<NackEntry> out;
    if (!limits_.nackEnabled || !nextId_ || pending_.empty()) return out;
    const std::int64_t retryGap = limits_.fastNackDetect ? std::max<std::int64_t>(16'000, 3 * rttUs_ / 2 + 6'000)
                                                         : std::max<std::int64_t>(20'000, 3 * rttUs_ / 2 + 10'000);
    const std::uint32_t newest = pending_.rbegin()->first;
    const auto worthAsking = [&](std::int64_t sinceUs) { return nowUs + rttUs_ + 5'000 <= sinceUs + limits_.nackDeadlineUs; };
    for (auto& [id, p] : pending_) {
        if (p.Complete() || p.nackAttempts >= limits_.maxNackAttempts) continue;
        if (broken_ && !p.keyframe) continue;  // would be dropped as part of the broken chain anyway
        const bool newerStarted = id != newest;
        const bool tailSeen = limits_.fastNackDetect && (!p.parts.back().empty() || (p.parityCount && !p.parity.back().empty()));
        const std::int64_t quietUs = nowUs - p.lastArrivalUs;
        if (!newerStarted && quietUs < limits_.nackDelayUs && !(tailSeen && quietUs >= limits_.tailGuardUs)) continue;  // still arriving
        if (p.nackAttempts > 0 && nowUs - p.lastNackUs < retryGap) continue;
        if (!worthAsking(p.firstUs)) continue;  // past the deadline: let it go (IDR path)
        NackEntry e;
        e.frameId = id;
        for (std::size_t i = 0; i < p.parts.size(); ++i) {
            if (!p.parts[i].empty()) continue;
            // A group missing exactly one fragment whose parity is still to come will self-heal: skip it on
            // the first attempt only when the frame is the newest one (its parity may be in flight).
            if (p.parityCount && !newerStarted && p.parity[i % p.parityCount].empty()) {
                std::size_t miss = 0;
                for (std::size_t k = i % p.parityCount; k < p.parts.size(); k += p.parityCount) miss += p.parts[k].empty();
                if (miss == 1) continue;
            }
            e.indices.push_back(static_cast<std::uint16_t>(i));
        }
        if (e.indices.empty() || e.indices.size() > kMaxNackIndicesPerEntry) continue;  // nothing / an IDR is cheaper
        if (p.nacked.empty()) p.nacked.assign(p.count, false);
        for (auto i : e.indices) p.nacked[i] = true;
        ++p.nackAttempts;
        p.lastNackUs = nowUs;
        counters_.nackRequestedFragments += e.indices.size();
        ++counters_.nackRequestedFrames;
        out.push_back(std::move(e));
    }
    // Frames of which nothing at all arrived, but a newer frame did: ask for the whole frame (small P-frames).
    for (auto it = absent_.begin(); it != absent_.end();) {
        if (static_cast<std::int32_t>(it->first - *nextId_) < 0) it = absent_.erase(it);
        else ++it;
    }
    std::size_t asked = 0;
    for (std::uint32_t id = *nextId_; !broken_ && static_cast<std::int32_t>(id - newest) < 0 && asked < 4; ++id) {
        if (pending_.count(id)) continue;
        auto [it, inserted] = absent_.try_emplace(id);
        Absent& a = it->second;
        if (inserted) a.noticedUs = nowUs;
        if (a.attempts >= limits_.maxNackAttempts || (a.attempts > 0 && nowUs - a.lastNackUs < retryGap)) continue;
        if (!worthAsking(a.noticedUs)) continue;
        ++a.attempts;
        a.lastNackUs = nowUs;
        ++asked;
        ++counters_.nackRequestedFrames;
        out.push_back(NackEntry{id, true, {}});
    }
    return out;
}

void FrameReassembler::DropHead(ReassemblyOutput& out, IncompleteReason reason) {
    if (auto it = pending_.find(*nextId_); it != pending_.end()) {
        bufferedBytes_ -= it->second.bytes + it->second.parityBytes;
        counters_.missingFragmentsAtDrop += static_cast<std::uint64_t>(it->second.count - it->second.received);
        pending_.erase(it);
    } else {
        ++counters_.missingFragmentsAtDrop;  // the whole frame is missing (its fragment count is unknown)
    }
    absent_.erase(*nextId_);
    ++counters_.incomplete;
    switch (reason) {
        case IncompleteReason::Expired: ++counters_.incompleteExpired; break;
        case IncompleteReason::ReorderTimeout: ++counters_.incompleteReorderTimeout; break;
        case IncompleteReason::SupersededByKeyframe: ++counters_.incompleteSuperseded; break;
        case IncompleteReason::EvictedForLimits: ++counters_.evictedForLimits; break;
    }
    ++out.lostFrames;
    // R5.3 signalled only the transition into the broken state, so a lost IDR was never re-requested.
    if (limits_.signalEveryLoss || !broken_) out.needKeyframe = true;
    broken_ = true;
    ++*nextId_;
}

void FrameReassembler::Drain(std::int64_t nowUs, ReassemblyOutput& out) {
    while (nextId_ && !pending_.empty()) {
        auto head = pending_.find(*nextId_);
        if (head != pending_.end() && head->second.Complete()) {
            Partial p = std::move(head->second);
            pending_.erase(head);
            bufferedBytes_ -= p.bytes + p.parityBytes;
            absent_.erase(*nextId_);
            ++*nextId_;
            if (broken_ && !p.keyframe) {
                ++counters_.droppedBrokenChain;  // P-frame after a loss: the decoder must never see it
                continue;
            }
            broken_ = false;
            if (p.keyframe) {
                out.keyframeDelivered = true;
                ++counters_.keyframesDelivered;
            }
            ReassembledFrame rf;
            rf.frameId = *nextId_ - 1;
            rf.keyframe = p.keyframe;
            rf.payload.reserve(p.bytes);
            for (auto& part : p.parts) rf.payload.insert(rf.payload.end(), part.begin(), part.end());
            ++counters_.delivered;
            out.frames.push_back(std::move(rf));
            continue;
        }
        // Head missing or incomplete: decide whether to give up on it. With NACK the head may wait for its
        // retransmission up to RecoveryWaitUs (~2.5 RTT + 30 ms, <= the NACK deadline); without NACK a newer
        // complete frame forces the decision after reorderWaitUs, as in R5.3.
        std::int64_t headSince = 0;
        if (head != pending_.end()) {
            headSince = head->second.firstUs;
        } else if (auto a = absent_.find(*nextId_); a != absent_.end()) {
            headSince = a->second.noticedUs;
        } else {
            headSince = pending_.begin()->second.firstUs;
        }
        const bool headWaitedEnough = !limits_.nackEnabled || nowUs - headSince > RecoveryWaitUs();
        std::optional<IncompleteReason> giveUp;
        if (head != pending_.end() && nowUs - head->second.firstUs > limits_.maxAgeUs) giveUp = IncompleteReason::Expired;
        if (!giveUp) {
            for (const auto& [id, p] : pending_) {
                if (id == *nextId_ || !p.Complete()) continue;
                if (p.keyframe) {  // a newer complete IDR: everything before it is useless
                    giveUp = IncompleteReason::SupersededByKeyframe;
                    break;
                }
                if (nowUs - p.completedUs > limits_.reorderWaitUs && headWaitedEnough) {
                    giveUp = IncompleteReason::ReorderTimeout;
                    break;
                }
            }
        }
        if (!giveUp && head == pending_.end()) {
            // Whole head frame missing: give up once the oldest newer frame has waited too long.
            const auto& oldest = pending_.begin()->second;
            if (nowUs - oldest.firstUs > limits_.maxAgeUs) giveUp = IncompleteReason::Expired;
        }
        if (!giveUp && (pending_.size() > limits_.maxFramesInFlight || bufferedBytes_ > limits_.maxBufferedBytes)) {
            giveUp = IncompleteReason::EvictedForLimits;
        }
        if (!giveUp) break;
        DropHead(out, *giveUp);
    }
}

// ---- Impairment ------------------------------------------------------------------------------
bool Impairment::DropRx() noexcept {
    if (blackholeRx.load() || TestBlackholeAll().load()) return true;
    if (burstLeft > 0) {
        --burstLeft;
        return true;
    }
    const auto pm = lossPerMille.load();
    const auto bs = burstStartPerMille.load();
    if (pm == 0 && bs == 0) return false;
    std::uint32_t x = lcg.load();
    x = x * 1664525u + 1013904223u;
    lcg.store(x);
    const std::uint32_t r = (x >> 8) % 1000u;
    if (r < pm) return true;
    if (bs && ((x >> 4) % 1000u) < bs) {
        burstLeft = 1 + ((x >> 20) & 1u);  // this one + 1 or 2 more: bursts of 2-3
        return true;
    }
    return false;
}

bool Impairment::Reorder() noexcept {
    const auto pm = reorderPerMille.load();
    if (pm == 0) return false;
    std::uint32_t x = lcg.load();
    x = x * 22695477u + 1u;
    lcg.store(x);
    return ((x >> 8) % 1000u) < pm;
}

// ---- UdpSocket -------------------------------------------------------------------------------
std::unique_ptr<UdpSocket> UdpSocket::CreateVirtual(std::function<bool(const sockaddr_storage&, std::span<const std::uint8_t>)> send,
                                                    std::uint16_t localPort, std::function<void(UdpSocket*)> onClose) {
    std::unique_ptr<UdpSocket> s(new UdpSocket());
    s->virtualClose_ = std::move(onClose);
    s->virtualSend_ = std::move(send);
    s->localPort_ = localPort;
    return s;
}

void UdpSocket::PushVirtual(const sockaddr_storage& from, std::span<const std::uint8_t> data) {
    {
        std::lock_guard lock(vmu_);
        if (vq_.size() >= 4096) vq_.pop_front();  // bounded: drop the oldest, like a full socket buffer
        vq_.emplace_back(from, std::vector<std::uint8_t>(data.begin(), data.end()));
    }
    vcv_.notify_one();
}

void UdpSocket::Shutdown() noexcept {
    shutdown_ = true;
    std::lock_guard lock(vmu_);
    vcv_.notify_all();
}

UdpSocket::~UdpSocket() {
    if (virtualClose_) virtualClose_(this);
    if (s_ != INVALID_SOCKET) ::closesocket(s_);
}

Result<sockaddr_storage> UdpSocket::Resolve(const std::string& address, std::uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    hints.ai_flags = AI_NUMERICHOST;
    addrinfo* res = nullptr;
    const std::string portStr = std::to_string(port);
    if (::getaddrinfo(address.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) {
        hints.ai_flags = 0;
        if (::getaddrinfo(address.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) {
            return MakeError(ErrorCode::InvalidArgument, std::format("cannot resolve UDP address {}", address));
        }
    }
    sockaddr_storage ss{};
    std::memcpy(&ss, res->ai_addr, std::min<std::size_t>(res->ai_addrlen, sizeof(ss)));
    ::freeaddrinfo(res);
    return ss;
}

Result<std::unique_ptr<UdpSocket>> UdpSocket::Bind(const std::string& address, std::uint16_t port) {
    auto addr = Resolve(address.empty() ? std::string("0.0.0.0") : address, port);
    if (!addr) return std::unexpected(addr.error());
    std::unique_ptr<UdpSocket> u(new UdpSocket());
    u->family_ = addr->ss_family;
    u->s_ = ::socket(u->family_, SOCK_DGRAM, IPPROTO_UDP);
    if (u->s_ == INVALID_SOCKET) return MakeError(ErrorCode::IoError, "UDP socket() failed", ::WSAGetLastError());
    // Windows reports ICMP port-unreachable as WSAECONNRESET on the next recvfrom: disable that.
    BOOL newBehavior = FALSE;
    DWORD ret = 0;
    constexpr DWORD kSioUdpConnreset = _WSAIOW(IOC_VENDOR, 12);
    (void)::WSAIoctl(u->s_, kSioUdpConnreset, &newBehavior, sizeof(newBehavior), nullptr, 0, &ret, nullptr, nullptr);
    // R5.4: explicit receive AND send buffers (R5.3 set only a 1 MiB SO_RCVBUF and ignored errors; the Host
    // send side used the 64 KB default). Failures are logged, never fatal; the effective size is read back.
    const auto setBuf = [&](int opt, int want, const char* name) -> int {
        if (::setsockopt(u->s_, SOL_SOCKET, opt, reinterpret_cast<const char*>(&want), sizeof(want)) != 0) {
            ORBIT_LOG_WARN("udp", "setsockopt({}={}) failed: WSA {}", name, want, ::WSAGetLastError());
        }
        int got = 0;
        int gotLen = sizeof(got);
        if (::getsockopt(u->s_, SOL_SOCKET, opt, reinterpret_cast<char*>(&got), &gotLen) != 0) return 0;
        return got;
    };
    u->rcvBuf_ = setBuf(SO_RCVBUF, kSocketRcvBufBytes, "SO_RCVBUF");
    u->sndBuf_ = setBuf(SO_SNDBUF, kSocketSndBufBytes, "SO_SNDBUF");
    const int len = u->family_ == AF_INET6 ? static_cast<int>(sizeof(sockaddr_in6)) : static_cast<int>(sizeof(sockaddr_in));
    if (::bind(u->s_, reinterpret_cast<const sockaddr*>(&*addr), len) != 0) {
        return MakeError(ErrorCode::IoError, std::format("UDP bind to {}:{} failed", address, port), ::WSAGetLastError());
    }
    sockaddr_storage local{};
    int localLen = sizeof(local);
    if (::getsockname(u->s_, reinterpret_cast<sockaddr*>(&local), &localLen) == 0) {
        u->localPort_ = local.ss_family == AF_INET6 ? ntohs(reinterpret_cast<sockaddr_in6*>(&local)->sin6_port)
                                                    : ntohs(reinterpret_cast<sockaddr_in*>(&local)->sin_port);
    }
    return u;
}

Status UdpSocket::SendTo(const sockaddr_storage& to, std::span<const std::uint8_t> data) {
    if (data.size() > kMaxDirectDatagram) return MakeError(ErrorCode::InvalidArgument, "datagram exceeds MTU budget");
    if (virtualSend_) return virtualSend_(to, data) ? Ok() : Status(MakeError(ErrorCode::IoError, "virtual UDP send failed"));
    const int len = to.ss_family == AF_INET6 ? static_cast<int>(sizeof(sockaddr_in6)) : static_cast<int>(sizeof(sockaddr_in));
    const int n = ::sendto(s_, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), 0,
                           reinterpret_cast<const sockaddr*>(&to), len);
    if (n != static_cast<int>(data.size())) return MakeError(ErrorCode::IoError, "UDP sendto failed", ::WSAGetLastError());
    return Ok();
}

Result<std::optional<std::size_t>> UdpSocket::RecvFrom(std::span<std::uint8_t> buffer, std::uint32_t timeoutMs,
                                                       sockaddr_storage& from) {
    if (shutdown_.load()) return MakeError(ErrorCode::Closed, "UDP socket shut down");
    if (virtualSend_) {  // R8.0: datagrams are pushed by the UdpMux that owns the real socket
        std::unique_lock lock(vmu_);
        if (!vcv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return !vq_.empty() || shutdown_.load(); })) {
            return std::optional<std::size_t>{};
        }
        if (shutdown_.load()) return MakeError(ErrorCode::Closed, "UDP socket shut down");
        auto d = std::move(vq_.front());
        vq_.pop_front();
        const std::size_t k = std::min(buffer.size(), d.second.size());
        std::memcpy(buffer.data(), d.second.data(), k);
        from = d.first;
        return std::optional<std::size_t>{k};
    }
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(s_, &rs);
    timeval tv{static_cast<long>(timeoutMs / 1000), static_cast<long>((timeoutMs % 1000) * 1000)};
    const int r = ::select(0, &rs, nullptr, nullptr, &tv);
    if (r == 0) return std::optional<std::size_t>{};
    if (r < 0) return MakeError(ErrorCode::IoError, "UDP select failed", ::WSAGetLastError());
    int fromLen = sizeof(from);
    const int n = ::recvfrom(s_, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0,
                             reinterpret_cast<sockaddr*>(&from), &fromLen);
    if (n < 0) {
        const int e = ::WSAGetLastError();
        if (e == WSAEMSGSIZE || e == WSAECONNRESET) return std::optional<std::size_t>{};  // oversized / ICMP noise: ignore
        return MakeError(ErrorCode::IoError, "UDP recvfrom failed", e);
    }
    return std::optional<std::size_t>{static_cast<std::size_t>(n)};
}

// ---- UdpMediaServer --------------------------------------------------------------------------
Result<std::unique_ptr<UdpMediaServer>> UdpMediaServer::Create(const std::string& bindAddress, Callbacks callbacks,
                                                                std::unique_ptr<UdpSocket> external) {
    std::unique_ptr<UdpMediaServer> s(new UdpMediaServer());
    s->callbacks_ = std::move(callbacks);
    if (external) {
        s->socket_ = std::move(external);  // R8.0: virtual socket on the punched Direct-P2P UDP socket (UdpMux)
    } else {
        auto sock = UdpSocket::Bind(bindAddress, 0);
        if (!sock) return std::unexpected(sock.error());
        s->socket_ = std::move(*sock);
    }
    UdpOfferMsg o;
    if (auto st = security::RandomBytes(o.key); !st) return std::unexpected(st.error());
    std::array<std::uint8_t, 4> sid{};
    do {
        if (auto st = security::RandomBytes(sid); !st) return std::unexpected(st.error());
        o.sessionId = GetU32(sid.data());
    } while (o.sessionId == 0);
    o.port = s->socket_->LocalPort();
    auto crypto = CryptoSession::Create(o.key, o.sessionId, Direction::HostToClient);
    if (!crypto) return std::unexpected(crypto.error());
    s->crypto_ = std::move(*crypto);
    s->offer_ = o;
    security::SecureZero(o.key.data(), o.key.size());
    s->stopEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!s->stopEvent_) return MakeError(ErrorCode::Internal, "CreateEvent failed for the UDP pacer", static_cast<long>(::GetLastError()));
    s->pacer_ = std::jthread([raw = s.get()](std::stop_token st) { raw->PacerLoop(st); });
    s->thread_ = std::jthread([raw = s.get()](std::stop_token st) { raw->RecvLoop(st); });
    return s;
}

UdpMediaServer::~UdpMediaServer() {
    Stop();
    if (stopEvent_) ::CloseHandle(stopEvent_);
    security::SecureZero(offer_.key.data(), offer_.key.size());
}

void UdpMediaServer::Stop() {
    // R5.4.4: signal everything first, then join, and only the destructor frees the socket / key / buffers.
    std::lock_guard stopLock(stopMutex_);
    if (stopped_.exchange(true)) return;
    pacer_.request_stop();
    thread_.request_stop();
    if (socket_) socket_->Shutdown();
    if (stopEvent_) ::SetEvent(stopEvent_);
    {
        std::lock_guard lock(pacerMutex_);  // no lost wake-up between the pacer's predicate check and its wait
    }
    pacerCv_.notify_all();
    const auto self = std::this_thread::get_id();
    if (pacer_.joinable() && pacer_.get_id() != self) pacer_.join();
    if (thread_.joinable() && thread_.get_id() != self) thread_.join();
}

Status UdpMediaServer::SendRaw(Channel ch, std::span<const std::uint8_t> plaintext) {
    if (stopped_.load()) return MakeError(ErrorCode::Closed, "UDP media server stopped");
    if (!peerValid_.load()) return MakeError(ErrorCode::Unavailable, "UDP peer not validated yet");
    auto dg = crypto_->Seal(ch, plaintext);
    if (!dg) return std::unexpected(dg.error());
    sockaddr_storage to;
    {
        std::lock_guard lock(peerMutex_);
        to = peer_;
    }
    if (impairment_.TxBlocked()) {
        ++sent_;
        return Ok();
    }
    auto st = socket_->SendTo(to, *dg);
    if (!st) {
        ++sendErrors_;
        return st;
    }
    ++sent_;
    sentBytes_ += dg->size();
    return Ok();
}

Status UdpMediaServer::SendVideo(std::span<const std::uint8_t> header, std::span<const std::uint8_t> bitstream, bool keyframe) {
    if (stopped_.load()) return MakeError(ErrorCode::Closed, "UDP media server stopped");
    if (asyncSendFailed_.exchange(false)) return MakeError(ErrorCode::IoError, "UDP paced send failed");
    if (!peerValid_.load()) return MakeError(ErrorCode::Unavailable, "UDP peer not validated yet");
    const bool v2 = peerV2_.load();
    const bool fec = v2 && fecEnabled_.load();
    const std::uint32_t frameId = nextFrameId_.fetch_add(1);
    const std::size_t budget = payloadBudget_.load();  // R8.0: 1164 (default) or 1380 after a Direct-P2P MTU probe
    auto frags = FragmentVideo(frameId, keyframe, header, bitstream, fec ? budget - kParityHeader : budget - kVideoFragHeader);
    if (!frags) return std::unexpected(frags.error());
    ++videoFramesSent_;
    const std::int64_t now0 = NowUs();
    if (v2 && nackEnabled_.load()) {
        std::lock_guard lock(rtxMutex_);
        rtx_.Store(frameId, *frags, now0);
    }
    std::vector<std::vector<std::uint8_t>> parity;
    if (fec) {
        double loss = 0;
        {
            std::lock_guard lock(fbMutex_);
            loss = lossEwmaPct_;
        }
        parity = BuildParity(*frags, ChooseParityCount(frags->size(), loss, keyframe));
        paritySent_ += parity.size();
    }
    if (!pacingEnabled_.load()) {
        for (const auto& f : *frags) {
            if (auto st = SendRaw(Channel::Video, f); !st) return st;
        }
        for (const auto& f : parity) {
            if (auto st = SendRaw(Channel::VideoParity, f); !st) return st;
        }
        return Ok();
    }
    // R5.4: hand the fragments to the pacer thread. Datagrams are sealed at transmit time, so their
    // sequence numbers stay in send order (the receiver's 128-entry replay window never sees a paced
    // fragment "behind" an audio packet sent meanwhile). Audio / ping / pong never wait for video.
    std::lock_guard lock(pacerMutex_);
    std::size_t bytes = 0;
    for (const auto& f : *frags) bytes += f.size();
    for (const auto& f : parity) bytes += f.size();
    constexpr std::size_t kMaxPacedBytes = 8u * 1024u * 1024u;
    if (pacedBytes_ + bytes > kMaxPacedBytes) return MakeError(ErrorCode::IoError, "UDP pacer backlog exceeded");
    const std::size_t total = frags->size() + parity.size();
    const auto sched = ComputePaceSchedule(total, bytes / total, keyframe, pace_);
    const std::int64_t base = std::max(now0, lastDueUs_);
    for (std::size_t i = 0; i < frags->size(); ++i) {
        paced_.push_back(Paced{std::move((*frags)[i]), base + sched[i], Channel::Video});
    }
    for (std::size_t i = 0; i < parity.size(); ++i) {  // parity last: it completes the groups
        paced_.push_back(Paced{std::move(parity[i]), base + sched[frags->size() + i], Channel::VideoParity});
    }
    pacedBytes_ += bytes;
    lastDueUs_ = base + sched.back();
    if (sched.back() > 0) ++pacedFrames_;
    if (sched.back() > maxSpreadUs_.load()) maxSpreadUs_ = sched.back();
    pacerCv_.notify_one();
    return Ok();
}

void UdpMediaServer::SetPacing(const PaceConfig& cfg) {
    {
        std::lock_guard lock(pacerMutex_);
        pace_ = cfg;
    }
    std::lock_guard lock(rtxMutex_);
    rtx_.SetLimits(RetransmitLimitsForFps(cfg.fps));
    const double rate = NackResendRateForFps(cfg.fps);
    rtxBudget_.SetRate(rate, rate / 7.5);  // burst 200 at 60 fps, 400 at 120
}

void UdpMediaServer::PacerLoop(std::stop_token st) {
    HANDLE timer = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    // R5.4.4: the wait is interruptible (stop event) and bounded (<= 100 ms per wait), so Stop() never waits
    // for a far due time. R5.4 waited on the timer with INFINITE and could not be woken by Stop().
    const auto waitUntil = [this, timer, &st](std::int64_t dueUs) {
        while (!st.stop_requested()) {
            const std::int64_t remaining = std::min<std::int64_t>(dueUs - NowUs(), 100'000);
            if (remaining <= 0) return;
            if (timer) {
                LARGE_INTEGER due{};
                due.QuadPart = -remaining * 10;
                if (::SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
                    const HANDLE hs[2] = {timer, static_cast<HANDLE>(stopEvent_)};
                    (void)::WaitForMultipleObjects(stopEvent_ ? 2u : 1u, hs, FALSE, 200);
                    continue;
                }
            }
            std::this_thread::sleep_for(std::chrono::microseconds(std::min<std::int64_t>(remaining, 1000)));
        }
    };
    while (!st.stop_requested()) {
        Paced item;
        {
            std::unique_lock lock(pacerMutex_);
            if (!pacerCv_.wait(lock, st, [this] { return !paced_.empty(); })) break;
            item = std::move(paced_.front());
            paced_.pop_front();
            pacedBytes_ -= item.plaintext.size();
        }
        waitUntil(item.dueUs);
        if (st.stop_requested()) break;
        if (auto s = SendRaw(item.channel, item.plaintext); !s) asyncSendFailed_ = true;
    }
    if (timer) ::CloseHandle(timer);
}

Status UdpMediaServer::SendAudio(std::span<const std::uint8_t> header, std::span<const std::uint8_t> data) {
    std::vector<std::uint8_t> p;
    p.reserve(header.size() + data.size());
    p.insert(p.end(), header.begin(), header.end());
    p.insert(p.end(), data.begin(), data.end());
    return SendRaw(Channel::Audio, p);
}

Status UdpMediaServer::SendPing(std::span<const std::uint8_t> payload) { return SendRaw(Channel::Ping, payload); }
Status UdpMediaServer::SendPong(std::span<const std::uint8_t> payload) { return SendRaw(Channel::Pong, payload); }

void UdpMediaServer::RecvLoop(std::stop_token st) {
    std::vector<std::uint8_t> buf(2048);
    while (!st.stop_requested()) {
        sockaddr_storage from{};
        auto r = socket_->RecvFrom(buf, 50, from);
        if (!r) {
            if (r.error().code == ErrorCode::Closed) return;
            continue;
        }
        if (!*r) continue;
        if (impairment_.DropRx()) continue;
        OpenError err{};
        auto o = crypto_->Open(std::span(buf.data(), **r), err);
        if (!o) continue;  // counted inside CryptoSession; unauthenticated data never reaches anything else
        lastRxUs_ = NowUs();
        ++received_;
        {
            std::lock_guard lock(peerMutex_);
            peer_ = from;  // only authenticated, fresh datagrams move the endpoint
        }
        switch (o->header.channel) {
            case Channel::Probe: {
                peerValid_ = true;
                (void)SendRaw(Channel::ProbeAck, o->plaintext);  // echo the client nonce, authenticated by our key
                break;
            }
            case Channel::Ping:
                (void)SendRaw(Channel::Pong, o->plaintext);  // client RTT probe: answer on the same path
                if (callbacks_.onPing) callbacks_.onPing(o->plaintext);
                break;
            case Channel::Pong:
                if (callbacks_.onPong) callbacks_.onPong(o->plaintext);
                break;
            case Channel::Nack:
                if (peerV2_.load() && nackEnabled_.load()) HandleNack(o->plaintext, NowUs());
                break;
            case Channel::Feedback:
                HandleFeedback(o->plaintext);
                break;
            default:
                break;  // host never receives media
        }
    }
}

void UdpMediaServer::HandleNack(std::span<const std::uint8_t> payload, std::int64_t nowUs) {
    auto entries = DecodeNack(payload);
    if (!entries) return;  // authenticated but malformed: ignore
    ++nackReceived_;
    std::vector<std::vector<std::uint8_t>> resend;
    {
        std::lock_guard lock(rtxMutex_);
        std::uint64_t missing = 0;
        for (const auto& e : *entries) {
            auto frags = rtx_.Lookup(e, nowUs, 15'000, missing);
            for (auto& f : frags) resend.push_back(std::move(f));
        }
        nackMissing_ += missing;
        std::size_t allowed = 0;
        while (allowed < resend.size() && rtxBudget_.Take(nowUs)) ++allowed;
        nackRateLimited_ += resend.size() - allowed;
        resend.resize(allowed);
    }
    for (const auto& f : resend) {
        if (SendRaw(Channel::Video, f)) ++nackResent_;
    }
}

void UdpMediaServer::HandleFeedback(std::span<const std::uint8_t> payload) {
    auto fb = DecodeFeedback(payload);
    if (!fb) return;
    std::lock_guard lock(fbMutex_);
    if (feedbackReports_ > 0 && fb->datagramsReceived >= feedback_.datagramsReceived && fb->lostDatagrams >= feedback_.lostDatagrams) {
        const double rx = static_cast<double>(fb->datagramsReceived - feedback_.datagramsReceived);
        const double lost = static_cast<double>(fb->lostDatagrams - feedback_.lostDatagrams);
        if (rx + lost >= 20) {  // ignore near-empty intervals (static scene)
            const double pct = 100.0 * lost / (rx + lost);
            // Fast attack, slow release: parity ramps up within one report, decays over a few seconds.
            lossEwmaPct_ = pct > lossEwmaPct_ ? 0.6 * pct + 0.4 * lossEwmaPct_ : 0.85 * lossEwmaPct_ + 0.15 * pct;
        }
    }
    feedback_ = *fb;
    ++feedbackReports_;
}

MediaCounters UdpMediaServer::Stats() const {
    MediaCounters m;
    const auto c = crypto_->Stats();
    m.datagramsSent = sent_.load();
    m.bytesSent = sentBytes_.load();
    m.sendErrors = sendErrors_.load();
    m.datagramsReceived = received_.load();
    m.replayRejects = c.replayRejects;
    m.authFailures = c.authFailures;
    m.malformed = c.malformed;
    m.wrongSession = c.wrongSession;
    m.lostDatagrams = c.highestPeerSeq > c.opened ? c.highestPeerSeq - c.opened : 0;
    m.lastRxUs = lastRxUs_.load();
    m.videoFramesSent = videoFramesSent_.load();
    m.paritySent = paritySent_.load();
    m.nackReceived = nackReceived_.load();
    m.nackResent = nackResent_.load();
    m.nackMissing = nackMissing_.load();
    m.nackRateLimited = nackRateLimited_.load();
    {
        std::lock_guard lock(fbMutex_);
        m.feedback = feedback_;
        m.feedbackReports = feedbackReports_;
        m.feedbackLossPct = lossEwmaPct_;
    }
    m.pacedFrames = pacedFrames_.load();
    m.maxPaceSpreadUs = maxSpreadUs_.load();
    m.rcvBufBytes = socket_->RcvBufBytes();
    m.sndBufBytes = socket_->SndBufBytes();
    return m;
}

// ---- UdpMediaClient --------------------------------------------------------------------------
Result<std::unique_ptr<UdpMediaClient>> UdpMediaClient::Create(const std::string& hostAddress, const UdpOfferMsg& offer,
                                                               Callbacks callbacks, ReassemblyLimits limits,
                                                               std::unique_ptr<UdpSocket> external) {
    std::unique_ptr<UdpMediaClient> c(new UdpMediaClient());
    c->callbacks_ = std::move(callbacks);
    c->hostV2_ = (offer.flags & kUdpOfferFlagV2) != 0;
    if (!c->hostV2_) limits.nackEnabled = false;  // an R5.3 host has no retransmit buffer
    c->reasm_ = FrameReassembler(limits);
    auto host = UdpSocket::Resolve(hostAddress, offer.port);
    if (!host) return std::unexpected(host.error());
    c->host_ = *host;
    if (external) {
        c->socket_ = std::move(external);
    } else {
        auto sock = UdpSocket::Bind(host->ss_family == AF_INET6 ? "::" : "0.0.0.0", 0);
        if (!sock) return std::unexpected(sock.error());
        c->socket_ = std::move(*sock);
    }
    auto crypto = CryptoSession::Create(offer.key, offer.sessionId, Direction::ClientToHost);
    if (!crypto) return std::unexpected(crypto.error());
    c->crypto_ = std::move(*crypto);
    if (auto st = security::RandomBytes(c->probeNonce_); !st) return std::unexpected(st.error());
    c->thread_ = std::jthread([raw = c.get()](std::stop_token st) { raw->RecvLoop(st); });
    return c;
}

UdpMediaClient::~UdpMediaClient() { Stop(); }

void UdpMediaClient::Stop() {
    // R5.4.4: idempotent and concurrent-safe (receiver fallback, session teardown and destructor may all call it).
    std::lock_guard stopLock(stopMutex_);
    if (stopped_.exchange(true)) return;
    thread_.request_stop();
    if (socket_) socket_->Shutdown();
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
}

Status UdpMediaClient::Probe(std::uint32_t timeoutMs) {
    const std::int64_t deadline = NowUs() + static_cast<std::int64_t>(timeoutMs) * 1000;
    std::int64_t nextSend = 0;
    while (NowUs() < deadline) {
        if (probeOk_.load()) return Ok();
        const std::int64_t now = NowUs();
        if (now >= nextSend) {
            auto dg = crypto_->Seal(Channel::Probe, probeNonce_);
            if (!dg) return std::unexpected(dg.error());
            if (!impairment_.TxBlocked()) {
                if (auto st = socket_->SendTo(host_, *dg); !st) ++sendErrors_;
                else { ++sent_; sentBytes_ += dg->size(); }
            }
            nextSend = now + kProbeIntervalUs;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return probeOk_.load() ? Ok() : MakeError(ErrorCode::Timeout, "UDP probe timed out (UDP blocked or filtered)");
}

Status UdpMediaClient::SendPing(std::span<const std::uint8_t> payload) {
    if (stopped_.load()) return MakeError(ErrorCode::Closed, "UDP media client stopped");
    auto dg = crypto_->Seal(Channel::Ping, payload);
    if (!dg) return std::unexpected(dg.error());
    if (impairment_.TxBlocked()) return Ok();
    if (auto st = socket_->SendTo(host_, *dg); !st) {
        ++sendErrors_;
        return st;
    }
    ++sent_;
    sentBytes_ += dg->size();
    return Ok();
}

void UdpMediaClient::ActivateVideo(std::int64_t nowUs, VideoLivenessWatchdog::Config watchdog) {
    std::lock_guard lock(reasmMutex_);
    keyPolicy_.Arm(nowUs);
    watchdog_ = VideoLivenessWatchdog(watchdog);
    watchdog_.Arm(nowUs);
}

bool UdpMediaClient::VideoStalled(std::int64_t nowUs) const {
    std::lock_guard lock(reasmMutex_);
    return watchdog_.Stalled(nowUs);
}

void UdpMediaClient::SetRttUs(std::int64_t rttUs) {
    std::lock_guard lock(reasmMutex_);
    keyPolicy_.SetRttUs(rttUs);
    reasm_.SetRttUs(rttUs);
    rttUs_ = rttUs;
}

void UdpMediaClient::SetTargetFps(std::uint32_t fps) {
    std::lock_guard lock(reasmMutex_);
    reasm_.SetTargetFps(fps);
}

// Called with the reassembly output of one Add/Poll: updates the IDR policy and watchdog (under the
// lock), then runs the callbacks outside it.
void UdpMediaClient::Deliver(ReassemblyOutput& out, std::int64_t now) {
    bool requestKey = false;
    {
        std::lock_guard lock(reasmMutex_);
        if (out.needKeyframe) keyPolicy_.OnLoss();
        if (out.keyframeDelivered) keyPolicy_.OnKeyframeDelivered();
        if (!out.frames.empty()) watchdog_.OnProgress(now);
        requestKey = keyPolicy_.Poll(now);
    }
    if (requestKey && callbacks_.onVideoLoss) callbacks_.onVideoLoss();
    for (auto& f : out.frames) {
        if (callbacks_.onVideo) callbacks_.onVideo(std::move(f.payload), f.keyframe);
    }
}

void UdpMediaClient::Handle(Opened&& o, std::int64_t now) {
    switch (o.header.channel) {
        case Channel::ProbeAck:
            if (o.plaintext.size() == probeNonce_.size() &&
                std::equal(o.plaintext.begin(), o.plaintext.end(), probeNonce_.begin())) {
                probeOk_ = true;
            }
            break;
        case Channel::Video: {
            ReassemblyOutput out;
            {
                std::lock_guard lock(reasmMutex_);
                ++videoFragments_;
                watchdog_.OnExpected(now);
                reasm_.Add(o.plaintext, now, out);
            }
            Deliver(out, now);
            break;
        }
        case Channel::VideoParity: {
            ReassemblyOutput out;
            {
                std::lock_guard lock(reasmMutex_);
                watchdog_.OnExpected(now);
                reasm_.AddParity(o.plaintext, now, out);
            }
            Deliver(out, now);
            break;
        }
        case Channel::Audio:
            ++audio_;
            if (callbacks_.onAudio) callbacks_.onAudio(o.plaintext);
            break;
        case Channel::Ping:
            // Host-initiated RTT probe: echo it back over UDP.
            if (auto dg = crypto_->Seal(Channel::Pong, o.plaintext); dg && !impairment_.TxBlocked()) {
                if (socket_->SendTo(host_, *dg)) {
                    ++sent_;
                    sentBytes_ += dg->size();
                }
            }
            break;
        case Channel::Pong:
            if (callbacks_.onPong) callbacks_.onPong(o.plaintext);
            break;
        default:
            break;
    }
}

void UdpMediaClient::SendControl(Channel ch, std::span<const std::uint8_t> plaintext) {
    auto dg = crypto_->Seal(ch, plaintext);
    if (!dg || impairment_.TxBlocked()) return;
    if (socket_->SendTo(host_, *dg)) {
        ++sent_;
        sentBytes_ += dg->size();
    } else {
        ++sendErrors_;
    }
}

void UdpMediaClient::Process(std::span<const std::uint8_t> datagram, std::int64_t now) {
    if (impairment_.DropRx() || (datagram.size() > 8 && impairment_.DropChannel(datagram[8]))) return;
    OpenError err{};
    if (auto o = crypto_->Open(datagram, err)) {
        lastRxUs_ = now;
        ++received_;
        Handle(std::move(*o), now);
    }
}

void UdpMediaClient::RecvLoop(std::stop_token st) {
    std::vector<std::uint8_t> buf(2048);
    while (!st.stop_requested()) {
        sockaddr_storage from{};
        auto r = socket_->RecvFrom(buf, 2, from);
        const std::int64_t now = NowUs();
        if (!r) {
            if (r.error().code == ErrorCode::Closed) return;
            continue;
        }
        if (*r) {
            std::span<const std::uint8_t> d(buf.data(), **r);
            if (heldDatagram_.empty() && impairment_.Reorder()) {
                heldDatagram_.assign(d.begin(), d.end());  // deliver it after the next datagram
            } else {
                Process(d, now);
                if (!heldDatagram_.empty()) {
                    auto held = std::move(heldDatagram_);
                    heldDatagram_.clear();
                    Process(held, now);
                }
            }
        }
        ReassemblyOutput out;
        std::vector<NackEntry> nacks;
        bool sendFeedback = false;
        UdpFeedback fb;
        {
            std::lock_guard lock(reasmMutex_);
            reasm_.Poll(now, out);
            // R5.4: selective NACK (bounded by the reassembler: deadline, attempts, retry spacing) and
            // loss feedback every 500 ms, both only towards a v2 host.
            if (hostV2_ && now - lastNackSendUs_ >= 2'000) {
                nacks = reasm_.CollectNacks(now);
                if (!nacks.empty()) lastNackSendUs_ = now;
            }
            if (hostV2_ && now >= nextFeedbackUs_) {
                nextFeedbackUs_ = now + 500'000;
                const auto c = crypto_->Stats();
                const auto& s = reasm_.Stats();
                fb.datagramsReceived = c.opened;
                fb.lostDatagrams = c.highestPeerSeq > c.opened ? c.highestPeerSeq - c.opened : 0;
                fb.framesDelivered = s.delivered;
                fb.framesIncomplete = s.incomplete;
                fb.fecRecovered = s.fecRecovered;
                fb.nackRecoveredFragments = s.nackRecoveredFragments;
                fb.rttUs = static_cast<std::uint32_t>(std::clamp<std::int64_t>(rttUs_.load(), 0, 0x7FFFFFFF));
                sendFeedback = true;
            }
        }
        for (const auto& dg : EncodeNacks(nacks)) {
            SendControl(Channel::Nack, dg);
            ++nackDatagramsSent_;
        }
        if (sendFeedback) SendControl(Channel::Feedback, EncodeFeedback(fb));
        Deliver(out, now);  // also fires deferred / retried IDR requests
    }
}

MediaCounters UdpMediaClient::Stats() const {
    MediaCounters m;
    const auto c = crypto_->Stats();
    m.datagramsSent = sent_.load();
    m.bytesSent = sentBytes_.load();
    m.sendErrors = sendErrors_.load();
    m.datagramsReceived = received_.load();
    m.replayRejects = c.replayRejects;
    m.authFailures = c.authFailures;
    m.malformed = c.malformed;
    m.wrongSession = c.wrongSession;
    m.lostDatagrams = c.highestPeerSeq > c.opened ? c.highestPeerSeq - c.opened : 0;
    {
        std::lock_guard lock(reasmMutex_);
        const auto& r = reasm_.Stats();
        m.framesCompleted = r.completed;
        m.framesIncomplete = r.incomplete;
        m.framesDroppedBrokenChain = r.droppedBrokenChain;
        m.framesDelivered = r.delivered;
        m.keyframesDelivered = r.keyframesDelivered;
        m.incompleteExpired = r.incompleteExpired;
        m.incompleteReorderTimeout = r.incompleteReorderTimeout;
        m.incompleteSuperseded = r.incompleteSuperseded;
        m.incompleteEvicted = r.evictedForLimits;
        m.missingFragmentsAtDrop = r.missingFragmentsAtDrop;
        m.fragmentsMalformed = r.malformed;
        m.fragmentsDuplicate = r.duplicateFragments;
        m.fragmentsLate = r.late;
        m.videoFragmentsReceived = videoFragments_;
        m.keyframeRequests = keyPolicy_.Requests();
        m.awaitingKeyframe = reasm_.AwaitingKeyframe();
        m.parityReceived = r.parityReceived;
        m.fecRecovered = r.fecRecovered;
        m.fecRejected = r.fecRejected;
        m.nackRequestedFragments = r.nackRequestedFragments;
        m.nackRecoveredFragments = r.nackRecoveredFragments;
        m.nackRecoveredFrames = r.nackRecoveredFrames;
        m.nackDatagramsSent = nackDatagramsSent_;
    }
    m.audioPackets = audio_.load();
    m.lastRxUs = lastRxUs_.load();
    m.rcvBufBytes = socket_->RcvBufBytes();
    m.sndBufBytes = socket_->SndBufBytes();
    return m;
}

}  // namespace orbit::net::udp
