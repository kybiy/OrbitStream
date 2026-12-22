#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>

#include "core/Result.h"

namespace orbit::net {

// Abstract bidirectional framed byte stream implemented by TcpSocket and TlsChannel.
class ByteStream {
public:
    virtual ~ByteStream() = default;
    [[nodiscard]] virtual Status SendAll(std::initializer_list<std::span<const std::uint8_t>> parts) = 0;
    [[nodiscard]] virtual Result<std::size_t> Receive(std::span<std::uint8_t> buffer, std::uint32_t timeoutMs) = 0;
    virtual void Shutdown() noexcept = 0;
};

}  // namespace orbit::net
