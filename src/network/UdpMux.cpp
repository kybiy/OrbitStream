#include "network/UdpMux.h"

#include <cstring>

namespace orbit::net {

bool UdpMux::IsControl(std::span<const std::uint8_t> d) noexcept {
    return d.size() >= 4 && d[0] == 'O' && d[1] == 'S' && (d[2] == 'R' || d[2] == 'P') && d[3] == '1';
}

std::optional<DatagramIo::Datagram> UdpMux::ControlPlane::Recv(int timeoutMs) {
    std::unique_lock lock(mu_);
    if (stopped_ && q_.empty()) {  // keep the callers' loops from spinning while the mux is stopped
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(std::max(timeoutMs, 1)));
        return std::nullopt;
    }
    if (!cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return !q_.empty() || stopped_; }) || q_.empty()) return std::nullopt;
    auto d = std::move(q_.front());
    q_.pop_front();
    return d;
}

void UdpMux::ControlPlane::Push(Datagram&& d) {
    {
        std::lock_guard lock(mu_);
        if (q_.size() >= 2048) q_.pop_front();
        q_.push_back(std::move(d));
    }
    cv_.notify_one();
}

void UdpMux::ControlPlane::Wake() {
    {
        std::lock_guard lock(mu_);
        stopped_ = true;
    }
    cv_.notify_all();
}

UdpMux::UdpMux(DatagramIo& io, Ipv4Endpoint peer) : io_(io), peer_(peer), control_(*this) {
    gate_->io = &io;
    thread_ = std::jthread([this](std::stop_token st) { Loop(st); });
}

UdpMux::~UdpMux() { Stop(); }

void UdpMux::Stop() noexcept {
    {
        std::lock_guard lock(gate_->mu);
        gate_->io = nullptr;  // sockets that outlive the mux now fail their sends cleanly
    }
    thread_.request_stop();
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
    control_.Wake();
    std::lock_guard lock(media_->mu);
    if (media_->s) media_->s->Shutdown();
}

std::unique_ptr<udp::UdpSocket> UdpMux::MediaSocket(std::uint16_t localPort) {
    auto s = udp::UdpSocket::CreateVirtual(
        [gate = gate_, peer = peer_](const sockaddr_storage&, std::span<const std::uint8_t> d) {
            std::lock_guard lock(gate->mu);
            return gate->io != nullptr && gate->io->Send(peer, d, false);
        },
        localPort,
        [slot = media_](udp::UdpSocket* self) {
            std::lock_guard lock(slot->mu);
            if (slot->s == self) slot->s = nullptr;
        });
    std::lock_guard lock(media_->mu);
    media_->s = s.get();
    return s;
}

void UdpMux::Loop(std::stop_token st) {
    while (!st.stop_requested()) {
        auto d = io_.Recv(5);
        if (!d) continue;
        if (IsControl(d->bytes)) {
            ++controlPackets_;
            control_.Push(std::move(*d));
        } else {
            ++mediaPackets_;
            sockaddr_storage ss{};
            const sockaddr_in a = d->from.ToSockaddr();
            std::memcpy(&ss, &a, sizeof(a));
            std::lock_guard lock(media_->mu);
            if (media_->s) media_->s->PushVirtual(ss, d->bytes);
        }
    }
}

}  // namespace orbit::net
