#pragma once
// R8.0: ONE punched UDP socket, two planes. A CGNAT only ever sees a single 5-tuple.
//   control plane  "OSR1" (reliable stream segments) / "OSP1" (punch, keepalive, MTU probe)  -> Control() DatagramIo
//   media plane    everything else (UDP-GCM "OUDP" datagrams: video / audio / ping / FEC / NACK) -> MediaSocket()
// The mux owns the receive loop; both planes send through the same underlying DatagramIo.
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#include "network/UdpHolePuncher.h"
#include "network/UdpTransport.h"

namespace orbit::net {

class UdpMux {
public:
    UdpMux(DatagramIo& io, Ipv4Endpoint peer);
    ~UdpMux();  // stops the receive thread, wakes every blocked reader
    UdpMux(const UdpMux&) = delete;
    UdpMux& operator=(const UdpMux&) = delete;

    [[nodiscard]] DatagramIo& Control() noexcept { return control_; }
    // Virtual UDP socket for UdpMediaServer / UdpMediaClient (Create(..., external)). Its LocalPort() is `localPort`.
    [[nodiscard]] std::unique_ptr<udp::UdpSocket> MediaSocket(std::uint16_t localPort);
    void Stop() noexcept;

    [[nodiscard]] static bool IsControl(std::span<const std::uint8_t> d) noexcept;
    [[nodiscard]] std::uint64_t ControlPackets() const noexcept { return controlPackets_.load(); }
    [[nodiscard]] std::uint64_t MediaPackets() const noexcept { return mediaPackets_.load(); }

private:
    class ControlPlane final : public DatagramIo {
    public:
        explicit ControlPlane(UdpMux& m) : m_(m) {}
        bool Send(const Ipv4Endpoint& to, std::span<const std::uint8_t> bytes, bool dontFragment) override {
            return m_.io_.Send(to, bytes, dontFragment);
        }
        std::optional<Datagram> Recv(int timeoutMs) override;
        void Push(Datagram&& d);
        void Wake();

    private:
        UdpMux& m_;
        std::mutex mu_;
        std::condition_variable cv_;
        std::deque<Datagram> q_;
        bool stopped_ = false;
    };
    void Loop(std::stop_token st);

    DatagramIo& io_;
    Ipv4Endpoint peer_;
    ControlPlane control_;
    struct MediaSlot {
        std::mutex mu;
        udp::UdpSocket* s = nullptr;  // owned by the media server/client; cleared when that socket is destroyed
    };
    std::shared_ptr<MediaSlot> media_ = std::make_shared<MediaSlot>();
    struct SendGate {  // media sockets may outlive the mux (their owner is released later): they send through this gate
        std::mutex mu;
        DatagramIo* io = nullptr;
    };
    std::shared_ptr<SendGate> gate_ = std::make_shared<SendGate>();
    std::atomic<std::uint64_t> controlPackets_{0}, mediaPackets_{0};
    std::jthread thread_;
};

}  // namespace orbit::net
