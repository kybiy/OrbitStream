#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>

#include "core/ByteStream.h"
#include "core/Result.h"
#include "network/Protocol.h"

namespace orbit::net {

// RAII Winsock initialisation (one per process / per main()).
// Plain-language explanation of a Winsock error for the UI (empty when there is no better text).
[[nodiscard]] std::string_view ExplainWsaError(int err) noexcept;

// Address to put in a pairing invitation for a host bound to bindAddress (LAN IPv4 when bound to all).
[[nodiscard]] std::string InvitationAddress(const std::string& bindAddress);

class WinsockScope {
public:
    WinsockScope();
    ~WinsockScope();
    WinsockScope(const WinsockScope&) = delete;
    WinsockScope& operator=(const WinsockScope&) = delete;
    [[nodiscard]] bool Ok() const noexcept { return ok_; }

private:
    bool ok_ = false;
};

[[nodiscard]] bool IsLoopbackAddress(const sockaddr_storage& addr) noexcept;

// Owning TCP socket. All endpoints are restricted to loopback in this
// development build (enforced here, not only in configuration).
class TcpSocket : public ByteStream {
public:
    TcpSocket() = default;
    explicit TcpSocket(SOCKET s) noexcept : s_(s) {}
    ~TcpSocket() override { Close(); }
    TcpSocket(TcpSocket&& o) noexcept : s_(o.s_.exchange(INVALID_SOCKET)) {}
    TcpSocket& operator=(TcpSocket&& o) noexcept {
        if (this != &o) {
            Close();
            s_ = o.s_.exchange(INVALID_SOCKET);
        }
        return *this;
    }
    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    static Result<TcpSocket> ListenLoopback(const std::string& address, std::uint16_t port);
    static Result<TcpSocket> ConnectLoopback(const std::string& address, std::uint16_t port, std::uint32_t timeoutMs);
    static Result<TcpSocket> Listen(const std::string& address, std::uint16_t port, bool allowLan);
    static Result<TcpSocket> Connect(const std::string& address, std::uint16_t port, std::uint32_t timeoutMs, bool allowLan);

    // Waits up to timeoutMs for a client; nullopt on timeout. Non-loopback peers are refused unless allowLan is true.
    [[nodiscard]] Result<std::optional<TcpSocket>> Accept(std::uint32_t timeoutMs, std::string& peer, bool allowLan = false);

    [[nodiscard]] Status SendAll(std::initializer_list<std::span<const std::uint8_t>> parts) override;
    // Returns bytes received (>0), Closed on orderly shutdown, Timeout when nothing arrived.
    [[nodiscard]] Result<std::size_t> Receive(std::span<std::uint8_t> buffer, std::uint32_t timeoutMs) override;

    // Wakes up threads blocked in send/recv on this socket (thread-safe).
    void Shutdown() noexcept override;
    void Close() noexcept;
    [[nodiscard]] bool Valid() const noexcept { return s_ != INVALID_SOCKET; }

private:
    std::atomic<SOCKET> s_{INVALID_SOCKET};
    // select() does not wake up on a *local* shutdown(), so blocked readers also
    // poll this flag (at most one select() timeout slice later).
    std::atomic<bool> shutdown_{false};
};

// Framed, sequenced message connection over a TcpSocket.
// Send() is thread-safe; Receive() must be called from a single thread.
class MessageChannel {
public:
    explicit MessageChannel(TcpSocket socket) : stream_(std::make_unique<TcpSocket>(std::move(socket))) {}
    explicit MessageChannel(std::unique_ptr<ByteStream> stream) : stream_(std::move(stream)) {}

    [[nodiscard]] Status Send(MessageType type, std::span<const std::uint8_t> payload);
    [[nodiscard]] Status Send(MessageType type, std::span<const std::uint8_t> part1, std::span<const std::uint8_t> part2);
    // Returns nullopt on timeout. Errors (protocol / closed) are fatal.
    [[nodiscard]] Result<std::optional<Message>> Receive(std::uint32_t timeoutMs);
    void Shutdown() noexcept { if (stream_) stream_->Shutdown(); }

    [[nodiscard]] std::uint64_t BytesSent() const noexcept { return bytesSent_; }
    [[nodiscard]] std::uint64_t BytesReceived() const noexcept { return bytesReceived_; }

private:
    std::unique_ptr<ByteStream> stream_;
    MessageParser parser_;
    std::mutex sendMutex_;
    std::uint32_t sendSequence_ = 0;
    std::atomic<std::uint64_t> bytesSent_{0}, bytesReceived_{0};
    std::vector<std::uint8_t> recvBuffer_ = std::vector<std::uint8_t>(256 * 1024);
};

}  // namespace orbit::net
