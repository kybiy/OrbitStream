#pragma once

#include <cstdint>
#include <string>

namespace orbit::host {

// R4.2: incoming connection attempts since hosting started, for the network diagnostics. The result
// text is the sanitized reason (never a pairing code or another secret).
struct ConnectionReport {
    std::uint32_t attempts = 0, succeeded = 0, failed = 0;
    std::string lastPeer, lastResult;
    bool lastOk = false;
    std::int64_t lastUnix = 0;
};

}  // namespace orbit::host
