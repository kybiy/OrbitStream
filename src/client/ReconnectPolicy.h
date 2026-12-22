#pragma once

#include <array>
#include <cstdint>
#include <format>
#include <string>

namespace orbit::client {

// R7.0 graceful auto-reconnect. Only an unexpected network drop of a session that was streaming
// reconnects; everything the user or the Host decided (Disconnect, "Close game & disconnect",
// Host stop/kick, auth or consent denial, protocol errors) ends the session for good.
enum class SessionEndCause : std::uint8_t {
    NetworkError,    // TLS receive failed / no data from the Host for 12 s
    HostClosed,      // the Host sent Disconnect (kick, close game & disconnect, normal close)
    HostStopped,     // the Host sent Disconnect(HostStopped)
    UserDisconnect,  // the local user pressed Disconnect / closed the window
    UserCloseGame,   // the local user asked "Close game & disconnect"
    AuthDenied,      // pairing / credential / consent refused
    ProtocolError,   // malformed message: reconnecting would repeat it
};

inline constexpr int kAutoReconnectMaxAttempts = 5;
inline constexpr std::array<std::int64_t, kAutoReconnectMaxAttempts> kAutoReconnectDelayMs{1000, 2000, 4000, 6000, 8000};

[[nodiscard]] constexpr bool ShouldAutoReconnect(SessionEndCause cause, bool enabled, bool userCancelled) noexcept {
    return enabled && !userCancelled && cause == SessionEndCause::NetworkError;
}

// R8.1: a Direct-P2P path is single-use. With a rendezvous (Mode B) both sides exchange fresh codes by themselves; in
// Mode A a person has to carry them, so retrying would only loop.
[[nodiscard]] constexpr bool CanReconnectUnattended(bool direct, bool hasRendezvous) noexcept { return !direct || hasRendezvous; }

// attempt: 1..kAutoReconnectMaxAttempts (clamped).
[[nodiscard]] constexpr std::int64_t AutoReconnectDelayMs(int attempt) noexcept {
    if (attempt < 1) attempt = 1;
    if (attempt > kAutoReconnectMaxAttempts) attempt = kAutoReconnectMaxAttempts;
    return kAutoReconnectDelayMs[static_cast<std::size_t>(attempt - 1)];
}

// The Host's Disconnect payload (net::DisconnectReason): 3 = HostStopped, anything else = closed on purpose.
[[nodiscard]] constexpr SessionEndCause ClassifyHostDisconnect(std::uint8_t reason) noexcept {
    return reason == 3 ? SessionEndCause::HostStopped : SessionEndCause::HostClosed;
}

[[nodiscard]] constexpr const char* ToString(SessionEndCause c) noexcept {
    switch (c) {
        case SessionEndCause::NetworkError: return "network-error";
        case SessionEndCause::HostClosed: return "host-closed";
        case SessionEndCause::HostStopped: return "host-stopped";
        case SessionEndCause::UserDisconnect: return "user-disconnect";
        case SessionEndCause::UserCloseGame: return "user-close-game";
        case SessionEndCause::AuthDenied: return "auth-denied";
        case SessionEndCause::ProtocolError: return "protocol-error";
    }
    return "unknown";
}

// pt-BR banner (English when the UI language is English): "Conexão perdida — reconectando (tentativa 2/5)..."
[[nodiscard]] inline std::wstring ReconnectBanner(int attempt, int max, bool portuguese) {
    return portuguese ? std::format(L"Conexão perdida — reconectando (tentativa {}/{})...", attempt, max)
                      : std::format(L"Connection lost — reconnecting (attempt {}/{})...", attempt, max);
}

}  // namespace orbit::client
