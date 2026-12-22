#pragma once
// R8.0 test helper: in-memory internet with cone / symmetric NAT boxes (strict address+port filtering at arrival)
// and optional random loss. Offline and deterministic enough for CI.
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <random>

#include "core/Clock.h"
#include "network/UdpHolePuncher.h"

namespace orbit::testing {
using net::Ipv4Endpoint;

constexpr std::uint32_t Ip(int a, int b, int c, int d) {
    return (static_cast<std::uint32_t>(a) << 24) | (static_cast<std::uint32_t>(b) << 16) | (static_cast<std::uint32_t>(c) << 8) |
           static_cast<std::uint32_t>(d);
}

// ---- in-memory internet with NAT boxes ----------------------------------------------------------------------
struct SimInternet {
    std::mutex mu;
    std::condition_variable cv;
    std::map<Ipv4Endpoint, std::deque<std::pair<std::int64_t, net::DatagramIo::Datagram>>, decltype([](const Ipv4Endpoint& a, const Ipv4Endpoint& b) {
                 return a.ip != b.ip ? a.ip < b.ip : a.port < b.port;
             })> boxes;
    std::size_t maxDatagram = 65'507;  // path bottleneck (UDP payload bytes)
    std::atomic<int> droppedTooBig{0};
    std::atomic<std::uint32_t> lossPerMille{0};  // random loss on every delivery
    std::atomic<int> droppedLoss{0};
    std::minstd_rand rng{12345};
    void Deliver(const Ipv4Endpoint& to, net::DatagramIo::Datagram d) {
        {
            std::lock_guard lock(mu);
            if (d.bytes.size() > maxDatagram) {
                ++droppedTooBig;
                return;
            }
            if (lossPerMille.load() != 0 && rng() % 1000 < lossPerMille.load()) {
                ++droppedLoss;
                return;
            }
            boxes[to].emplace_back(NowUs(), std::move(d));
        }
        cv.notify_all();
    }
};

// One PC behind a NAT. Cone = endpoint-independent mapping (one public port for every destination);
// symmetric = a new public port per destination. Filtering is address-and-port dependent (the strict CGNAT case):
// inbound traffic is dropped until the inside host has sent to that exact remote endpoint.
class NatSide final : public net::DatagramIo {
public:
    NatSide(SimInternet& net, std::uint32_t publicIp, bool symmetric) : net_(net), publicIp_(publicIp), symmetric_(symmetric) {}
    bool Send(const Ipv4Endpoint& to, std::span<const std::uint8_t> bytes, bool) override {
        Ipv4Endpoint pub;
        {
            std::lock_guard lock(mu_);
            pub = MappingFor(to);
            permitted_.emplace(std::pair{to.ip, to.port}, NowUs());
        }
        net_.Deliver(to, {pub, std::vector<std::uint8_t>(bytes.begin(), bytes.end())});
        return true;
    }
    std::optional<Datagram> Recv(int timeoutMs) override {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        std::unique_lock lock(net_.mu);
        while (true) {
            for (auto& [ep, q] : net_.boxes) {
                if (ep.ip != publicIp_ || !OwnsPort(ep.port)) continue;
                while (!q.empty()) {
                    auto [arrivedUs, d] = std::move(q.front());
                    q.pop_front();
                    bool ok;
                    {
                        // The NAT decides when the datagram ARRIVES: only remotes we had already sent to pass.
                        std::lock_guard l2(mu_);
                        const auto it = permitted_.find({d.from.ip, d.from.port});
                        ok = it != permitted_.end() && it->second <= arrivedUs;
                    }
                    if (ok) return d;
                    ++filtered;
                }
            }
            if (net_.cv.wait_until(lock, until) == std::cv_status::timeout) return std::nullopt;
        }
    }
    // What a STUN server at `server` would report for this host (creates the mapping like a real Binding request).
    Ipv4Endpoint StunMapping(const Ipv4Endpoint& server) {
        std::lock_guard lock(mu_);
        return MappingFor(server);
    }
    std::atomic<int> filtered{0};

private:
    Ipv4Endpoint MappingFor(const Ipv4Endpoint& to) {
        const std::uint64_t key = symmetric_ ? (static_cast<std::uint64_t>(to.ip) << 16 | to.port) : 0;
        auto it = ports_.find(key);
        if (it == ports_.end()) it = ports_.emplace(key, static_cast<std::uint16_t>(40'000 + ports_.size() * 7)).first;
        return {publicIp_, it->second};
    }
    bool OwnsPort(std::uint16_t p) {
        std::lock_guard lock(mu_);
        for (const auto& [k, v] : ports_) {
            if (v == p) return true;
        }
        return false;
    }
    SimInternet& net_;
    std::uint32_t publicIp_;
    bool symmetric_;
    std::mutex mu_;
    std::map<std::uint64_t, std::uint16_t> ports_;
    std::map<std::pair<std::uint32_t, std::uint16_t>, std::int64_t> permitted_;  // remote -> first outbound time
};

}  // namespace orbit::testing
