#include "core/Result.h"

#include <format>

namespace orbit {

std::string_view ToString(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::InvalidArgument: return "InvalidArgument";
        case ErrorCode::NotSupported: return "NotSupported";
        case ErrorCode::Unavailable: return "Unavailable";
        case ErrorCode::Timeout: return "Timeout";
        case ErrorCode::Cancelled: return "Cancelled";
        case ErrorCode::AccessLost: return "AccessLost";
        case ErrorCode::DeviceLost: return "DeviceLost";
        case ErrorCode::ProtocolError: return "ProtocolError";
        case ErrorCode::AuthFailed: return "AuthFailed";
        case ErrorCode::PermissionDenied: return "PermissionDenied";
        case ErrorCode::IoError: return "IoError";
        case ErrorCode::Closed: return "Closed";
        case ErrorCode::ResourceExhausted: return "ResourceExhausted";
        case ErrorCode::Internal: return "Internal";
        case ErrorCode::NotFound: return "NotFound";
    }
    return "Unknown";
}

std::string Error::Describe() const {
    if (native != 0) {
        return std::format("{}: {} (0x{:08X})", ToString(code), message, static_cast<unsigned long>(native));
    }
    return std::format("{}: {}", ToString(code), message);
}

}  // namespace orbit
