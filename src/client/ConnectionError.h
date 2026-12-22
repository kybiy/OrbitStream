#pragma once

// Client connection failures in plain language (R4.2). One classified record per failed attempt:
// the stage where it failed, what kind of failure it is, the system error code, whether trying
// again can help, and Portuguese/English text. Pure: no sockets, unit tested.

#include <cstdint>
#include <string>
#include <string_view>

#include "core/Result.h"

namespace orbit::client {

enum class ConnStage : std::uint8_t { None, Input, Tcp, Tls, Identity, Authentication, Session };

enum class ConnFailure : std::uint8_t {
    None,
    InvalidAddress,     // the typed address / invitation cannot be used
    InvalidCode,        // the pairing code is malformed (checked before connecting)
    HostUnknown,        // no fingerprint to pin: paste the invitation
    Refused,            // TCP RST: nothing listening on that address:port
    Timeout,            // no answer at all (wrong address, other network, VPN down, packets dropped)
    Unreachable,        // no route to the address
    TlsFailed,          // TCP worked but the TLS handshake did not
    IdentityMismatch,   // TLS fingerprint differs from the pinned one
    WrongCode,          // the host rejected the pairing code
    CodeExpired,        // the host's pairing code expired
    LockedOut,          // too many failures: the host paused pairing for a while
    DeviceNotPaired,    // stored device credential revoked / unknown
    ConsentRefused,     // the host user declined
    Busy,               // the host is streaming to another client
    VersionMismatch,    // different OrbitStream versions
    ConnectionLost,     // an established session dropped
    Other,
};

struct ConnError {
    ConnStage stage = ConnStage::None;
    ConnFailure kind = ConnFailure::None;
    long systemCode = 0;     // WSA / SChannel code when known
    std::string technical;   // sanitized technical text (never contains secrets)
    [[nodiscard]] bool Empty() const noexcept { return kind == ConnFailure::None; }
};

// Classifiers for each stage. `afterStreaming` = the session had been working before.
[[nodiscard]] ConnError ClassifyTcpError(const Error& e);
[[nodiscard]] ConnError ClassifyTlsError(const Error& e);
[[nodiscard]] ConnError ClassifyHandshakeError(const Error& e);

// Only failures that can go away by themselves are retried; configuration and authentication
// failures stop at once so the real reason is shown.
[[nodiscard]] bool IsTransient(const ConnError& e, bool afterStreaming) noexcept;

[[nodiscard]] std::wstring FailureTitle(ConnFailure k);    // one line, localized
[[nodiscard]] std::wstring FailureAdvice(ConnFailure k);   // what to check, localized
[[nodiscard]] std::wstring StageName(ConnStage s);
// "Stage: TCP · code 10060 · attempts 1 · <technical>" (localized labels, no secrets).
[[nodiscard]] std::wstring TechnicalDetails(const ConnError& e, int attempts);

}  // namespace orbit::client
