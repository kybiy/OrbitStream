#pragma once
// R8.0 Direct P2P without VPN: signaling tokens (Mode A) and the per-session link
//   STUN -> simultaneous punch -> MTU probe -> single-socket mux -> reliable control stream (+ UDP-GCM media socket).
// Security: no new crypto. The control stream carries the existing Schannel TLS (Host RSA-3072 identity, fingerprint
// pinning) and OrbitStream pairing; tokens only carry public endpoints, a punch nonce and a short fingerprint hint.
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/ByteStream.h"
#include "core/Result.h"
#include "network/ReliableUdpChannel.h"
#include "network/StunClient.h"
#include "network/UdpHolePuncher.h"
#include "network/UdpMux.h"

namespace orbit::net {

// ---- Mode A: copy / paste tokens ------------------------------------------------------------------------------
struct DirectOffer {  // Host -> Client
    NatMapping nat = NatMapping::Unknown;
    std::array<std::uint8_t, 32> fingerprint{};  // Host certificate SHA-256: the Client pins it (the token travels over a channel the user trusts)
    PunchNonce nonce{};
    std::vector<Ipv4Endpoint> candidates;  // STUN public endpoint first, then LAN addresses
};
struct DirectAnswer {  // Client -> Host
    NatMapping nat = NatMapping::Unknown;
    std::array<std::uint8_t, 8> nonceTag{};  // first 8 bytes of SHA-256(nonce): binds the answer to its offer
    std::vector<Ipv4Endpoint> candidates;
};
inline constexpr std::size_t kMaxTokenCandidates = 6;
inline constexpr std::string_view kOfferPrefix = "OSO1-";
inline constexpr std::string_view kAnswerPrefix = "OSA1-";

// Cleans pasted text: a token is pulled out of surrounding text / quotes / line wraps; anything else (room code,
// URL) is only trimmed.
[[nodiscard]] std::string NormalizePastedP2p(std::string_view text);

[[nodiscard]] std::string EncodeOfferToken(const DirectOffer& o);
[[nodiscard]] Result<DirectOffer> DecodeOfferToken(std::string_view token);
[[nodiscard]] std::string EncodeAnswerToken(const DirectAnswer& a);
[[nodiscard]] Result<DirectAnswer> DecodeAnswerToken(std::string_view token);
[[nodiscard]] std::array<std::uint8_t, 8> NonceTag(const PunchNonce& nonce);

// ---- the link -------------------------------------------------------------------------------------------------
struct DirectLinkOptions {
    std::vector<StunServer> stunServers;  // empty -> DefaultStunServers() (NEVER used by ctest: tests inject `io`/`probe`)
    int stunTimeoutMs = 1500;
    int punchTimeoutMs = 9000;
    DatagramIo* io = nullptr;                    // tests: simulated NAT; null -> a real bound UDP socket
    std::function<NatProbeResult()> probe;       // tests: replaces the STUN probe
    std::uint16_t bindPort = 0;
    // Waiting for the other side (Mode A can take minutes): a STUN Binding every idleKeepaliveMs refreshes the NAT mapping
    // so the CGNAT pinhole the offer advertises does not expire. Empty + real socket -> the resolved default STUN servers.
    std::vector<Ipv4Endpoint> keepaliveTargets;
    int idleKeepaliveMs = 15000;
};

class DirectLink : public std::enable_shared_from_this<DirectLink> {
public:
    static Result<std::shared_ptr<DirectLink>> Open(PunchRole role, DirectLinkOptions opts);
    ~DirectLink();
    DirectLink(const DirectLink&) = delete;
    DirectLink& operator=(const DirectLink&) = delete;

    [[nodiscard]] const NatProbeResult& Nat() const noexcept { return nat_; }
    [[nodiscard]] const std::vector<Ipv4Endpoint>& Candidates() const noexcept { return candidates_; }

    // Host: creates the offer (fresh nonce) / Client: consumes it and creates the answer.
    [[nodiscard]] DirectOffer MakeOffer(std::span<const std::uint8_t, 32> fingerprint);
    [[nodiscard]] Result<DirectAnswer> AcceptOffer(const DirectOffer& offer);
    // Host: consumes the answer.
    [[nodiscard]] Status AcceptAnswer(const DirectAnswer& answer);

    // Punch (both roles, simultaneously), then the MTU probe (Client probes, Host answers), then the mux.
    [[nodiscard]] Status Connect(int timeoutMs, std::stop_token stop = {});
    [[nodiscard]] bool Connected() const noexcept { return mux_ != nullptr; }
    [[nodiscard]] const Ipv4Endpoint& Peer() const noexcept { return peer_; }
    [[nodiscard]] std::size_t PayloadBudget() const noexcept { return budget_; }  // 1164 or 1380
    [[nodiscard]] PunchRole Role() const noexcept { return role_; }
    [[nodiscard]] const std::array<std::uint8_t, 32>& PeerFingerprint() const noexcept { return peerFingerprint_; }  // Client: from the offer

    // Reliable control stream (TLS goes on top). Keeps the link alive for as long as it exists.
    [[nodiscard]] std::unique_ptr<ByteStream> OpenControlStream();
    // UDP-GCM media on the same punched socket (one virtual socket at a time; replaced by a re-probe).
    [[nodiscard]] std::unique_ptr<udp::UdpSocket> OpenMediaSocket();
    void Close();
    [[nodiscard]] std::uint64_t IdleKeepalivesSent() const noexcept { return idleSent_.load(); }

private:
    void StopIdleKeepalive();
    DirectLink() = default;
    PunchRole role_ = PunchRole::Host;
    DirectLinkOptions opts_;
    std::unique_ptr<DatagramIo> ownedIo_;
    DatagramIo* io_ = nullptr;
    std::uintptr_t sock_ = ~std::uintptr_t{0};
    std::uint16_t localPort_ = 0;
    NatProbeResult nat_;
    std::vector<Ipv4Endpoint> candidates_, peerCandidates_;
    PunchNonce nonce_{};
    std::array<std::uint8_t, 32> peerFingerprint_{};
    bool haveNonce_ = false;
    Ipv4Endpoint peer_;
    std::size_t budget_ = kSafeUdpPayload;
    std::unique_ptr<UdpMux> mux_;
    NatKeepalive keepalive_;
    std::jthread idleThread_;
    std::mutex idleMu_;
    std::condition_variable_any idleCv_;
    std::atomic<std::uint64_t> idleSent_{0};
    std::atomic<bool> closed_{false};
};

}  // namespace orbit::net
