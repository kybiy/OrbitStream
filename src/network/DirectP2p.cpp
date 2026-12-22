#include "network/DirectP2p.h"

#include <algorithm>
#include <cstring>

#include "core/Clock.h"
#include "core/Log.h"
#include "security/Crypto.h"

namespace orbit::net {
namespace {

constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string B64Encode(std::span<const std::uint8_t> d) {
    std::string out;
    std::uint32_t acc = 0;
    int bits = 0;
    for (auto b : d) {
        acc = (acc << 8) | b;
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            out.push_back(kB64[(acc >> bits) & 63]);
        }
    }
    if (bits) out.push_back(kB64[(acc << (6 - bits)) & 63]);
    return out;
}

std::optional<std::vector<std::uint8_t>> B64Decode(std::string_view s) {
    std::vector<std::uint8_t> out;
    std::uint32_t acc = 0;
    int bits = 0;
    for (char c : s) {
        const char* p = std::strchr(kB64, c);
        if (!p || c == '\0') return std::nullopt;
        acc = (acc << 6) | static_cast<std::uint32_t>(p - kB64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>(acc >> bits));
        }
    }
    return out;
}

// Whitespace / newlines from copy-paste are ignored.
std::string Clean(std::string_view t) {
    std::string s;
    for (char c : t) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '"' && c != '\'') s.push_back(c);
    }
    return s;
}

void PutEndpoints(std::vector<std::uint8_t>& p, const std::vector<Ipv4Endpoint>& v) {
    const auto n = static_cast<std::uint8_t>(std::min(v.size(), kMaxTokenCandidates));
    p.push_back(n);
    for (std::size_t i = 0; i < n; ++i) {
        for (int s = 24; s >= 0; s -= 8) p.push_back(static_cast<std::uint8_t>(v[i].ip >> s));
        p.push_back(static_cast<std::uint8_t>(v[i].port >> 8));
        p.push_back(static_cast<std::uint8_t>(v[i].port));
    }
}

bool GetEndpoints(std::span<const std::uint8_t> p, std::size_t& pos, std::vector<Ipv4Endpoint>& out) {
    if (pos >= p.size()) return false;
    const std::size_t n = p[pos++];
    if (n == 0 || n > kMaxTokenCandidates || pos + n * 6 > p.size()) return false;
    for (std::size_t i = 0; i < n; ++i, pos += 6) {
        Ipv4Endpoint e;
        e.ip = (static_cast<std::uint32_t>(p[pos]) << 24) | (static_cast<std::uint32_t>(p[pos + 1]) << 16) |
               (static_cast<std::uint32_t>(p[pos + 2]) << 8) | p[pos + 3];
        e.port = static_cast<std::uint16_t>((p[pos + 4] << 8) | p[pos + 5]);
        if (e.ip == 0 || e.port == 0) return false;
        out.push_back(e);
    }
    return true;
}

std::string Seal(std::string_view prefix, std::vector<std::uint8_t> payload) {
    const auto h = security::Sha256(payload);
    payload.insert(payload.end(), h->begin(), h->begin() + 4);  // tamper / typo check
    return std::string(prefix) + B64Encode(payload);
}

Result<std::vector<std::uint8_t>> Unseal(std::string_view prefix, std::string_view token) {
    const std::string s = Clean(token);
    if (s.size() < prefix.size() || s.compare(0, prefix.size(), prefix) != 0) {
        return MakeError(ErrorCode::InvalidArgument, "not an OrbitStream P2P token of the expected kind");
    }
    auto raw = B64Decode(std::string_view(s).substr(prefix.size()));
    if (!raw || raw->size() < 6 || raw->size() > 256) return MakeError(ErrorCode::InvalidArgument, "malformed P2P token");
    const std::span<const std::uint8_t> body(raw->data(), raw->size() - 4);
    const auto h = security::Sha256(body);
    if (!h || std::memcmp(h->data(), raw->data() + raw->size() - 4, 4) != 0) {
        return MakeError(ErrorCode::AuthFailed, "P2P token is corrupted or was altered");
    }
    return std::vector<std::uint8_t>(body.begin(), body.end());
}

}  // namespace

std::array<std::uint8_t, 8> NonceTag(const PunchNonce& nonce) {
    std::array<std::uint8_t, 8> t{};
    if (auto h = security::Sha256(nonce)) std::copy_n(h->begin(), 8, t.begin());
    return t;
}

std::string NormalizePastedP2p(std::string_view text) {
    constexpr std::string_view kSpace = " \t\r\n\"'<>`";
    std::size_t at = text.find(kOfferPrefix);
    if (at == std::string_view::npos) at = text.find(kAnswerPrefix);
    if (at == std::string_view::npos) {
        const auto a = text.find_first_not_of(kSpace);
        if (a == std::string_view::npos) return {};
        return std::string(text.substr(a, text.find_last_not_of(kSpace) - a + 1));
    }
    // Join whitespace-separated chunks until the checksum validates, so words after the token are never glued to it.
    const bool offer = text.substr(at).starts_with(kOfferPrefix);
    std::string joined, first;
    for (std::size_t i = at; i < text.size() && joined.size() <= 512;) {
        const std::size_t end = std::min(text.find_first_of(kSpace, i), text.size());
        joined.append(text.substr(i, end - i));
        if (first.empty()) first = joined;
        if (offer ? DecodeOfferToken(joined).has_value() : DecodeAnswerToken(joined).has_value()) return joined;
        i = std::min(text.find_first_not_of(kSpace, end), text.size());
    }
    return first;  // damaged: keep the token-looking part, the decoder reports the error
}

std::string EncodeOfferToken(const DirectOffer& o) {
    std::vector<std::uint8_t> p{1, static_cast<std::uint8_t>(o.nat)};
    p.insert(p.end(), o.fingerprint.begin(), o.fingerprint.end());
    p.insert(p.end(), o.nonce.begin(), o.nonce.end());
    PutEndpoints(p, o.candidates);
    return Seal(kOfferPrefix, std::move(p));
}

Result<DirectOffer> DecodeOfferToken(std::string_view token) {
    auto p = Unseal(kOfferPrefix, token);
    if (!p) return std::unexpected(p.error());
    if (p->size() < 2 + 32 + 32 + 1 || (*p)[0] != 1) return MakeError(ErrorCode::NotSupported, "unsupported P2P offer version");
    DirectOffer o;
    o.nat = static_cast<NatMapping>(std::min<std::uint8_t>((*p)[1], 2));
    std::copy_n(p->begin() + 2, 32, o.fingerprint.begin());
    std::copy_n(p->begin() + 34, 32, o.nonce.begin());
    std::size_t pos = 66;
    if (!GetEndpoints(*p, pos, o.candidates) || pos != p->size()) return MakeError(ErrorCode::InvalidArgument, "malformed P2P offer");
    return o;
}

std::string EncodeAnswerToken(const DirectAnswer& a) {
    std::vector<std::uint8_t> p{1, static_cast<std::uint8_t>(a.nat)};
    p.insert(p.end(), a.nonceTag.begin(), a.nonceTag.end());
    PutEndpoints(p, a.candidates);
    return Seal(kAnswerPrefix, std::move(p));
}

Result<DirectAnswer> DecodeAnswerToken(std::string_view token) {
    auto p = Unseal(kAnswerPrefix, token);
    if (!p) return std::unexpected(p.error());
    if (p->size() < 2 + 8 + 1 || (*p)[0] != 1) return MakeError(ErrorCode::NotSupported, "unsupported P2P answer version");
    DirectAnswer a;
    a.nat = static_cast<NatMapping>(std::min<std::uint8_t>((*p)[1], 2));
    std::copy_n(p->begin() + 2, 8, a.nonceTag.begin());
    std::size_t pos = 10;
    if (!GetEndpoints(*p, pos, a.candidates) || pos != p->size()) return MakeError(ErrorCode::InvalidArgument, "malformed P2P answer");
    return a;
}

// ---- DirectLink -----------------------------------------------------------------------------------------------
Result<std::shared_ptr<DirectLink>> DirectLink::Open(PunchRole role, DirectLinkOptions opts) {
    std::shared_ptr<DirectLink> l(new DirectLink());
    l->role_ = role;
    l->opts_ = std::move(opts);
    if (l->opts_.io) {
        l->io_ = l->opts_.io;
    } else {
        SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return MakeError(ErrorCode::IoError, "cannot create the P2P UDP socket", ::WSAGetLastError());
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(l->opts_.bindPort);
        if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
            const int e = ::WSAGetLastError();
            ::closesocket(s);
            return MakeError(ErrorCode::IoError, "cannot bind the P2P UDP socket", e);
        }
        int len = sizeof(a);
        ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
        l->localPort_ = ntohs(a.sin_port);
        int rcv = 8 * 1024 * 1024, snd = 4 * 1024 * 1024;
        ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv), sizeof(rcv));
        ::setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&snd), sizeof(snd));
        l->sock_ = static_cast<std::uintptr_t>(s);
        l->ownedIo_ = std::make_unique<SocketDatagramIo>(s);
        l->io_ = l->ownedIo_.get();
    }
    if (l->opts_.probe) {
        l->nat_ = l->opts_.probe();
    } else if (l->sock_ != ~std::uintptr_t{0}) {
        auto servers = l->opts_.stunServers.empty() ? DefaultStunServers() : l->opts_.stunServers;
        l->nat_ = ProbeNatOverSocket(static_cast<SOCKET>(l->sock_), servers, l->opts_.stunTimeoutMs);
    }
    if (l->nat_.publicEndpoint.port != 0) l->candidates_.push_back(l->nat_.publicEndpoint);
    if (l->localPort_ != 0) {
        for (auto ip : LocalIpv4Addresses()) {
            if (l->candidates_.size() >= kMaxTokenCandidates) break;
            l->candidates_.push_back(Ipv4Endpoint{ip, l->localPort_});
        }
    }
    if (l->opts_.keepaliveTargets.empty() && !l->opts_.probe && l->sock_ != ~std::uintptr_t{0}) {
        auto servers = l->opts_.stunServers.empty() ? DefaultStunServers() : l->opts_.stunServers;
        for (const auto& s : servers) {
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            addrinfo* res = nullptr;
            if (::getaddrinfo(s.host.c_str(), nullptr, &hints, &res) == 0 && res) {
                const auto* a = reinterpret_cast<const sockaddr_in*>(res->ai_addr);
                l->opts_.keepaliveTargets.push_back(Ipv4Endpoint{ntohl(a->sin_addr.s_addr), s.port});
                ::freeaddrinfo(res);
            }
        }
    }
    if (!l->opts_.keepaliveTargets.empty() && l->opts_.idleKeepaliveMs > 0) {
        DirectLink* raw = l.get();
        l->idleThread_ = std::jthread([raw](std::stop_token st) {
            std::unique_lock lock(raw->idleMu_);
            while (!st.stop_requested()) {
                if (raw->idleCv_.wait_for(lock, st, std::chrono::milliseconds(raw->opts_.idleKeepaliveMs), [] { return false; })) break;
                if (st.stop_requested()) break;
                StunTxId tx{};
                (void)security::RandomBytes(tx);
                const auto req = BuildStunBindingRequest(tx);
                for (const auto& t : raw->opts_.keepaliveTargets) (void)raw->io_->Send(t, req, false);
                ++raw->idleSent_;
            }
        });
    }
    if (l->candidates_.empty()) return MakeError(ErrorCode::Unavailable, "no usable UDP endpoint (STUN unreachable and no LAN address)");
    ORBIT_LOG_INFO("p2p", "direct link open: role={} nat={} candidates={}", role == PunchRole::Host ? "host" : "client",
                   ToString(l->nat_.mapping), l->candidates_.size());  // endpoints themselves are not logged
    return l;
}

DirectLink::~DirectLink() {
    Close();
    mux_.reset();  // only now: control streams / media sockets referencing the mux are gone (they hold shared_ptr<DirectLink>)
    ownedIo_.reset();
    if (sock_ != ~std::uintptr_t{0}) {
        ::closesocket(static_cast<SOCKET>(sock_));
        sock_ = ~std::uintptr_t{0};
    }
}

void DirectLink::StopIdleKeepalive() {
    idleThread_.request_stop();
    idleCv_.notify_all();
    if (idleThread_.joinable()) idleThread_.join();
}

void DirectLink::Close() {
    if (closed_.exchange(true)) return;
    StopIdleKeepalive();
    keepalive_.Stop();
    if (mux_) mux_->Stop();  // stops the planes; the objects stay valid until the destructor, so late users fail cleanly
}

DirectOffer DirectLink::MakeOffer(std::span<const std::uint8_t, 32> fingerprint) {
    (void)security::RandomBytes(nonce_);
    haveNonce_ = true;
    DirectOffer o;
    o.nat = nat_.mapping;
    std::copy_n(fingerprint.begin(), 32, o.fingerprint.begin());
    o.nonce = nonce_;
    o.candidates = candidates_;
    return o;
}

Result<DirectAnswer> DirectLink::AcceptOffer(const DirectOffer& offer) {
    if (offer.candidates.empty()) return MakeError(ErrorCode::InvalidArgument, "offer without endpoints");
    nonce_ = offer.nonce;
    peerFingerprint_ = offer.fingerprint;
    haveNonce_ = true;
    peerCandidates_ = offer.candidates;
    DirectAnswer a;
    a.nat = nat_.mapping;
    a.nonceTag = NonceTag(nonce_);
    a.candidates = candidates_;
    return a;
}

Status DirectLink::AcceptAnswer(const DirectAnswer& answer) {
    if (!haveNonce_) return MakeError(ErrorCode::InvalidArgument, "no offer was made");
    if (answer.nonceTag != NonceTag(nonce_)) return MakeError(ErrorCode::AuthFailed, "answer does not belong to this offer");
    peerCandidates_ = answer.candidates;
    return Ok();
}

Status DirectLink::Connect(int timeoutMs, std::stop_token stop) {
    if (!haveNonce_ || peerCandidates_.empty()) return MakeError(ErrorCode::InvalidArgument, "offer/answer exchange not completed");
    if (nat_.mapping == NatMapping::EndpointDependent) {
        ORBIT_LOG_WARN("p2p", "local NAT is endpoint-dependent (symmetric): hole punching will only work if the peer is cone");
    }
    // R8.1: the STUN keepalives keep running during the punch (Mode A: up to 5 minutes until the Host pastes the answer).
    auto pr = PunchHole(*io_, peerCandidates_, nonce_, role_, timeoutMs, stop);
    StopIdleKeepalive();
    if (!pr) return std::unexpected(pr.error());
    peer_ = pr->peer;
    std::size_t mtuSeen = 0;
    if (role_ == PunchRole::Client) {
        budget_ = ProbeDirectMtu(*io_, peer_, nonce_, role_, 300, kDirectUdpPayload);
    } else {
        // Host: answer the Client's MtuProbes for a bounded window; what it asked for (and we acked) is the budget.
        const std::int64_t end = NowUs() + 1'300'000;
        while (NowUs() < end && !stop.stop_requested()) {
            auto d = io_->Recv(20);
            if (!d) continue;
            if (auto pk = RespondToPunchFamily(*io_, *d, nonce_, role_); pk && pk->type == PunchType::MtuProbe) {
                mtuSeen = std::max(mtuSeen, pk->size);
            }
            if (mtuSeen >= kDirectUdpPayload + kUdpGcmOverhead && NowUs() > end - 700'000) break;  // got it; leave grace for retries
        }
        budget_ = mtuSeen >= kDirectUdpPayload + kUdpGcmOverhead ? kDirectUdpPayload : kSafeUdpPayload;
    }
    mux_ = std::make_unique<UdpMux>(*io_, peer_);
    keepalive_.Start(mux_->Control(), {peer_}, nonce_, role_, 15'000);
    ORBIT_LOG_INFO("p2p", "direct path established: attempts={} budget={} B", pr->attempts, budget_);
    return Ok();
}

namespace {
class OwnedStream final : public ByteStream {
public:
    OwnedStream(std::shared_ptr<DirectLink> keep, std::unique_ptr<ReliableUdpChannel> ch) : keep_(std::move(keep)), ch_(std::move(ch)) {}
    ~OwnedStream() override { ch_.reset(); }  // the channel first, then (member order) the link / mux
    Status SendAll(std::initializer_list<std::span<const std::uint8_t>> parts) override { return ch_->SendAll(parts); }
    Result<std::size_t> Receive(std::span<std::uint8_t> b, std::uint32_t t) override { return ch_->Receive(b, t); }
    void Shutdown() noexcept override { ch_->Shutdown(); }

private:
    std::shared_ptr<DirectLink> keep_;
    std::unique_ptr<ReliableUdpChannel> ch_;
};
}  // namespace

std::unique_ptr<ByteStream> DirectLink::OpenControlStream() {
    if (!mux_) return nullptr;
    const PunchNonce nonce = nonce_;
    const PunchRole role = role_;
    DatagramIo* control = &mux_->Control();
    auto ch = std::make_unique<ReliableUdpChannel>(*control, peer_, nonce_, role_, ReliableUdpConfig{},
                                                   [control, nonce, role](DatagramIo::Datagram&& d) {
                                                       (void)RespondToPunchFamily(*control, d, nonce, role);  // late punches / keepalives
                                                   });
    return std::make_unique<OwnedStream>(shared_from_this(), std::move(ch));
}

std::unique_ptr<udp::UdpSocket> DirectLink::OpenMediaSocket() {
    if (!mux_) return nullptr;
    return mux_->MediaSocket(peer_.port);
}

}  // namespace orbit::net
