#include "network/Socket.h"

#include <mstcpip.h>

#include <algorithm>
#include <format>
#include <vector>

#include "core/Clock.h"

namespace orbit::net {
namespace {

std::string_view ExplainWsaErrorImpl(int err) noexcept {
    switch (err) {
        case WSAECONNREFUSED: return "connection refused - nothing is listening there (host not started, wrong port, or the host is stopped)";
        case WSAETIMEDOUT: return "timed out - the host did not answer (wrong address, other network, or blocked by a firewall)";
        case WSAEHOSTUNREACH:
        case WSAENETUNREACH: return "host unreachable - check the address and that both PCs are on the same network";
        case WSAEADDRINUSE: return "the port is already in use by another program (or another OrbitStream host): choose another port";
        case WSAEACCES: return "access to this port was denied by Windows (reserved or excluded port range): choose another port";
        case WSAEADDRNOTAVAIL: return "this address does not belong to this PC: check the bind address";
        case WSAECONNRESET: return "the connection was reset by the other side (TLS mismatch, host stopped, or kicked)";
        case WSAECONNABORTED: return "the connection was aborted on this PC";
        case WSAENETDOWN: return "the network is down";
        default: return {};
    }
}

std::unexpected<Error> WsaFail(std::string_view what, int err = ::WSAGetLastError()) {
    ErrorCode code = ErrorCode::IoError;
    if (err == WSAETIMEDOUT) code = ErrorCode::Timeout;
    if (err == WSAECONNRESET || err == WSAECONNABORTED || err == WSAESHUTDOWN || err == WSAENOTSOCK) code = ErrorCode::Closed;
    if (err == WSAECONNREFUSED) code = ErrorCode::Unavailable;
    if (err == WSAEADDRINUSE) code = ErrorCode::Unavailable;
    const auto hint = ExplainWsaError(err);
    return MakeError(code, hint.empty() ? std::format("{} failed (WSA error {})", what, err)
                                         : std::format("{} failed: {} (WSA error {})", what, hint, err),
                     err);
}

Result<sockaddr_storage> ResolveAddress(const std::string& address, std::uint16_t port, bool allowLan, int& family) {
    sockaddr_storage ss{};
    if (address == "127.0.0.1" || address == "localhost") {
        auto* in = reinterpret_cast<sockaddr_in*>(&ss);
        in->sin_family = AF_INET;
        in->sin_port = ::htons(port);
        in->sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        family = AF_INET;
        return ss;
    }
    if (address == "::1") {
        auto* in6 = reinterpret_cast<sockaddr_in6*>(&ss);
        in6->sin6_family = AF_INET6;
        in6->sin6_port = ::htons(port);
        in6->sin6_addr = in6addr_loopback;
        family = AF_INET6;
        return ss;
    }
    if (!allowLan) {
        return MakeError(ErrorCode::PermissionDenied,
                         std::format("'{}' is not a loopback address; LAN streaming requires explicit opt-in and TLS", address));
    }
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    const std::string portStr = std::to_string(port);
    addrinfo* res = nullptr;
    const int rc = ::getaddrinfo(address.c_str(), portStr.c_str(), &hints, &res);
    if (rc != 0 || !res) {
        return MakeError(ErrorCode::InvalidArgument, std::format("cannot resolve address '{}' (gai error {})", address, rc));
    }
    for (addrinfo* p = res; p; p = p->ai_next) {
        if (p->ai_family == AF_INET || p->ai_family == AF_INET6) {
            std::memcpy(&ss, p->ai_addr, p->ai_addrlen);
            family = p->ai_family;
            ::freeaddrinfo(res);
            return ss;
        }
    }
    ::freeaddrinfo(res);
    return MakeError(ErrorCode::InvalidArgument, std::format("no IPv4/IPv6 address found for '{}'", address));
}

std::string FormatAddress(const sockaddr_storage& ss) {
    char host[INET6_ADDRSTRLEN]{};
    std::uint16_t port = 0;
    if (ss.ss_family == AF_INET) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(&ss);
        ::inet_ntop(AF_INET, &in->sin_addr, host, sizeof(host));
        port = ::ntohs(in->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(&ss);
        ::inet_ntop(AF_INET6, &in6->sin6_addr, host, sizeof(host));
        port = ::ntohs(in6->sin6_port);
    }
    return std::format("{}:{}", host, port);
}

void ConfigureStream(SOCKET s) {
    BOOL noDelay = TRUE;  // low latency: no Nagle coalescing
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
    // R5.4.2: 10 s send timeout tolerates transient 3-5 s WAN/VPN TCP retransmit stalls
    // without spuriously aborting a live TLS session mid-record, while still bounding stuck peers.
    DWORD sendTimeout = 10000;
    ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sendTimeout), sizeof(sendTimeout));

    // Loopback MSS is ~64 KiB, so a video frame is often a single segment and
    // the peer's delayed-ACK timer (up to 200 ms) would stall the next send.
    // ACK every segment instead (documented Windows ioctl, per socket only).
    BYTE ackFrequency = 1;
    DWORD returned = 0;
    ::WSAIoctl(s, SIO_TCP_SET_ACK_FREQUENCY, &ackFrequency, sizeof(ackFrequency), nullptr, 0, &returned, nullptr, nullptr);

    // Explicit, bounded kernel buffers: big enough for a keyframe burst (~150 KiB),
    // small enough that a slow link surfaces backpressure promptly to our bounded
    // codec-aware queue instead of hiding 300-400 ms of stale video in kernel RAM.
    int sendBuffer = 192 * 1024;
    ::setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sendBuffer), sizeof(sendBuffer));
    int recvBuffer = 1024 * 1024;
    ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&recvBuffer), sizeof(recvBuffer));
}

}  // namespace

WinsockScope::WinsockScope() {
    WSADATA data{};
    ok_ = ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
}
WinsockScope::~WinsockScope() {
    if (ok_) ::WSACleanup();
}

bool IsLoopbackAddress(const sockaddr_storage& ss) noexcept {
    if (ss.ss_family == AF_INET) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(&ss);
        return (::ntohl(in->sin_addr.s_addr) >> 24) == 127;
    }
    if (ss.ss_family == AF_INET6) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(&ss);
        return IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr) != 0;
    }
    return false;
}

Result<TcpSocket> TcpSocket::ListenLoopback(const std::string& address, std::uint16_t port) {
    return Listen(address, port, false);
}

Result<TcpSocket> TcpSocket::Listen(const std::string& address, std::uint16_t port, bool allowLan) {
    int family = AF_INET;
    auto addr = ResolveAddress(address, port, allowLan, family);
    if (!addr) return std::unexpected(addr.error());
    // WSA_FLAG_OVERLAPPED is essential: on a non-overlapped (synchronous) socket
    // Windows serialises I/O, so one thread blocked in select()/recv() would
    // stall another thread's send() for the whole timeout.
    TcpSocket sock(::WSASocketW(family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT));
    if (!sock.Valid()) return WsaFail("socket");
    BOOL exclusive = TRUE;  // no other process may bind the same port and steal connections
    ::setsockopt(sock.s_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    const int len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    if (::bind(sock.s_, reinterpret_cast<const sockaddr*>(&*addr), len) != 0) return WsaFail("bind");
    if (::listen(sock.s_, 4) != 0) return WsaFail("listen");
    return sock;
}

Result<TcpSocket> TcpSocket::ConnectLoopback(const std::string& address, std::uint16_t port, std::uint32_t timeoutMs) {
    return Connect(address, port, timeoutMs, false);
}

Result<TcpSocket> TcpSocket::Connect(const std::string& address, std::uint16_t port, std::uint32_t timeoutMs, bool allowLan) {
    int family = AF_INET;
    auto addr = ResolveAddress(address, port, allowLan, family);
    if (!addr) return std::unexpected(addr.error());
    TcpSocket sock(::WSASocketW(family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT));
    if (!sock.Valid()) return WsaFail("socket");
    u_long nonBlocking = 1;
    ::ioctlsocket(sock.s_, FIONBIO, &nonBlocking);
    const int len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    if (::connect(sock.s_, reinterpret_cast<const sockaddr*>(&*addr), len) != 0) {
        const int err = ::WSAGetLastError();
        if (err != WSAEWOULDBLOCK) return WsaFail("connect", err);
        fd_set wfds, efds;
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(sock.s_.load(), &wfds);
        FD_SET(sock.s_.load(), &efds);
        timeval tv{static_cast<long>(timeoutMs / 1000), static_cast<long>((timeoutMs % 1000) * 1000)};
        const int n = ::select(0, nullptr, &wfds, &efds, &tv);
        if (n == 0) return MakeError(ErrorCode::Timeout, "connect timed out");
        if (n < 0) return WsaFail("select(connect)");
        if (FD_ISSET(sock.s_.load(), &efds)) {
            int soErr = 0, soLen = sizeof(soErr);
            ::getsockopt(sock.s_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &soLen);
            return WsaFail("connect", soErr);
        }
    }
    nonBlocking = 0;
    ::ioctlsocket(sock.s_, FIONBIO, &nonBlocking);
    ConfigureStream(sock.s_);
    return sock;
}

Result<std::optional<TcpSocket>> TcpSocket::Accept(std::uint32_t timeoutMs, std::string& peer, bool allowLan) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s_.load(), &rfds);
    timeval tv{static_cast<long>(timeoutMs / 1000), static_cast<long>((timeoutMs % 1000) * 1000)};
    const int n = ::select(0, &rfds, nullptr, nullptr, &tv);
    if (n == 0) return std::optional<TcpSocket>{};
    if (n < 0) return WsaFail("select(accept)");
    sockaddr_storage ss{};
    int len = sizeof(ss);
    TcpSocket client(::accept(s_, reinterpret_cast<sockaddr*>(&ss), &len));
    if (!client.Valid()) return WsaFail("accept");
    peer = FormatAddress(ss);
    if (!allowLan && !IsLoopbackAddress(ss)) {  // defence in depth: refuse non-loopback peers unless LAN enabled
        return MakeError(ErrorCode::PermissionDenied, std::format("refused non-loopback peer {}", peer));
    }
    ConfigureStream(client.s_);
    return std::optional<TcpSocket>(std::move(client));
}

Status TcpSocket::SendAll(std::initializer_list<std::span<const std::uint8_t>> parts) {
    std::vector<WSABUF> bufs;
    bufs.reserve(parts.size());
    for (const auto& p : parts) {
        if (!p.empty()) bufs.push_back(WSABUF{static_cast<ULONG>(p.size()), reinterpret_cast<CHAR*>(const_cast<std::uint8_t*>(p.data()))});
    }
    std::size_t index = 0;
    while (index < bufs.size()) {
        DWORD sent = 0;
        if (::WSASend(s_, &bufs[index], static_cast<DWORD>(bufs.size() - index), &sent, 0, nullptr, nullptr) != 0) {
            return WsaFail("send");
        }
        // Advance over fully / partially sent buffers.
        while (index < bufs.size() && sent >= bufs[index].len) {
            sent -= bufs[index].len;
            ++index;
        }
        if (index < bufs.size() && sent > 0) {
            bufs[index].buf += sent;
            bufs[index].len -= sent;
        }
    }
    return Ok();
}

Result<std::size_t> TcpSocket::Receive(std::span<std::uint8_t> buffer, std::uint32_t timeoutMs) {
    if (shutdown_) return MakeError(ErrorCode::Closed, "connection shut down locally");
    const SOCKET s = s_.load();
    if (s == INVALID_SOCKET) return MakeError(ErrorCode::Closed, "socket closed");
    const std::int64_t deadline = NowUs() + static_cast<std::int64_t>(timeoutMs) * 1000;
    while (true) {
        if (shutdown_) return MakeError(ErrorCode::Closed, "connection shut down locally");
        const std::int64_t remainingUs = deadline - NowUs();
        const std::int64_t sliceUs = remainingUs <= 0 ? 0 : std::min<std::int64_t>(remainingUs, 50'000);
        // Wait in short slices so a local Shutdown() is noticed promptly while still
        // honoring the caller's full timeoutMs budget.
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        timeval tv{static_cast<long>(sliceUs / 1'000'000), static_cast<long>(sliceUs % 1'000'000)};
        const int n = ::select(0, &rfds, nullptr, nullptr, &tv);
        if (shutdown_) return MakeError(ErrorCode::Closed, "connection shut down locally");
        if (n < 0) return WsaFail("select(recv)");
        if (n > 0) break;
        if (NowUs() >= deadline) return MakeError(ErrorCode::Timeout, "receive timeout");
    }
    const int got = ::recv(s, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0);
    if (got == 0) return MakeError(ErrorCode::Closed, "peer closed the connection");
    if (got < 0) return WsaFail("recv");
    return static_cast<std::size_t>(got);
}

void TcpSocket::Shutdown() noexcept {
    shutdown_ = true;
    const SOCKET s = s_.load();
    if (s != INVALID_SOCKET) ::shutdown(s, SD_BOTH);
}

void TcpSocket::Close() noexcept {
    const SOCKET s = s_.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) ::closesocket(s);
}

// ---------------------------------------------------------------------------

Status MessageChannel::Send(MessageType type, std::span<const std::uint8_t> payload) {
    return Send(type, payload, {});
}

Status MessageChannel::Send(MessageType type, std::span<const std::uint8_t> part1, std::span<const std::uint8_t> part2) {
    const std::size_t total = part1.size() + part2.size();
    if (total > MaxPayloadFor(type)) return MakeError(ErrorCode::InvalidArgument, "payload exceeds protocol limit");
    std::lock_guard lock(sendMutex_);
    MessageHeader h;
    h.type = type;
    h.payloadLength = static_cast<std::uint32_t>(total);
    h.sequence = sendSequence_++;
    const auto header = EncodeHeader(h);
    ORBIT_TRY(stream_->SendAll({std::span<const std::uint8_t>(header), part1, part2}));
    bytesSent_ += kHeaderSize + total;
    return Ok();
}

Result<std::optional<Message>> MessageChannel::Receive(std::uint32_t timeoutMs) {
    const std::int64_t deadline = NowUs() + static_cast<std::int64_t>(timeoutMs) * 1000;
    while (true) {
        auto next = parser_.Next();
        if (!next) return std::unexpected(next.error());
        if (*next) return next;
        const std::int64_t remainingUs = deadline - NowUs();
        if (remainingUs <= 0) return std::optional<Message>{};
        const auto sliceMs = static_cast<std::uint32_t>((remainingUs + 999) / 1000);
        auto got = stream_->Receive(recvBuffer_, sliceMs);
        if (!got) {
            if (got.error().code == ErrorCode::Timeout) {
                if (NowUs() >= deadline) return std::optional<Message>{};
                continue;
            }
            return std::unexpected(got.error());
        }
        bytesReceived_ += *got;
        ORBIT_TRY(parser_.Feed(std::span<const std::uint8_t>(recvBuffer_.data(), *got)));
    }
}

}  // namespace orbit::net

namespace orbit::net {

std::string InvitationAddress(const std::string& bindAddress) {
    if (bindAddress != "0.0.0.0" && bindAddress != "::" && !bindAddress.empty()) return bindAddress;
    // Bound to every interface: offer the first private (RFC 1918) IPv4 address of this PC.
    char name[256] = {};
    if (::gethostname(name, sizeof(name)) != 0) return "127.0.0.1";
    addrinfo hints{};
    hints.ai_family = AF_INET;
    addrinfo* res = nullptr;
    if (::getaddrinfo(name, nullptr, &hints, &res) != 0 || !res) return "127.0.0.1";
    std::string best = "127.0.0.1";
    for (auto* p = res; p; p = p->ai_next) {
        const auto* sin = reinterpret_cast<const sockaddr_in*>(p->ai_addr);
        const auto b = reinterpret_cast<const std::uint8_t*>(&sin->sin_addr);
        const bool priv = b[0] == 10 || (b[0] == 172 && b[1] >= 16 && b[1] <= 31) || (b[0] == 192 && b[1] == 168);
        if (priv) {
            best = std::format("{}.{}.{}.{}", b[0], b[1], b[2], b[3]);
            break;
        }
    }
    ::freeaddrinfo(res);
    return best;
}

}  // namespace orbit::net

namespace orbit::net {
std::string_view ExplainWsaError(int err) noexcept { return ExplainWsaErrorImpl(err); }
}  // namespace orbit::net
