#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace orbit {

enum class ErrorCode : std::uint8_t {
    InvalidArgument,
    NotSupported,      // feature/codec/hardware path is not available on this system
    Unavailable,       // resource temporarily unavailable (e.g. secure desktop shown)
    Timeout,
    Cancelled,
    AccessLost,        // DXGI duplication access lost; caller should recreate
    DeviceLost,        // D3D device removed/reset
    ProtocolError,     // malformed or unexpected network data
    AuthFailed,
    PermissionDenied,
    IoError,
    Closed,
    ResourceExhausted,
    Internal,
    NotFound,          // missing file / unknown or no-longer-paired device
};

[[nodiscard]] std::string_view ToString(ErrorCode code) noexcept;

struct Error {
    ErrorCode code = ErrorCode::Internal;
    std::string message;
    long native = 0;  // HRESULT / NVENCSTATUS / WSA error when relevant

    [[nodiscard]] std::string Describe() const;
};

template <class T>
using Result = std::expected<T, Error>;
using Status = std::expected<void, Error>;

[[nodiscard]] inline std::unexpected<Error> MakeError(ErrorCode code, std::string message, long native = 0) {
    return std::unexpected<Error>(Error{code, std::move(message), native});
}

[[nodiscard]] inline Status Ok() { return {}; }

}  // namespace orbit

// Propagate an error from an expression returning Status/Result<T>.
#define ORBIT_TRY(expr)                                         \
    do {                                                        \
        if (auto orbit_try_r_ = (expr); !orbit_try_r_)          \
            return std::unexpected(std::move(orbit_try_r_.error())); \
    } while (0)
