#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

#include "network/Protocol.h"

namespace orbit::host {

// R7.0 live stream control: a ClientPreferences that arrives while a game is Playing (the Quick Overlay's
// bitrate presets and its ABR toggle) is applied to the running NVENC session without restarting capture.
// Resolution / FPS changes still wait for the next game start (they need a new encoder session).
struct LivePreferenceChange {
    std::uint32_t bitrateKbps = 0;  // 0 = unchanged
    int adaptiveBitrate = -1;       // -1 unchanged, 0 off, 1 on
    [[nodiscard]] bool Any() const noexcept { return bitrateKbps != 0 || adaptiveBitrate >= 0; }
};

[[nodiscard]] constexpr std::uint32_t DesiredBitrateKbps(const net::ClientPreferencesMsg& p) noexcept {
    return p.requestedBitrateKbps != 0 ? p.requestedBitrateKbps : p.maxBitrateKbps;
}

// The first preferences of a session are launch-time limits, never a live change.
[[nodiscard]] constexpr LivePreferenceChange DiffLivePreferences(const std::optional<net::ClientPreferencesMsg>& prev,
                                                                 const net::ClientPreferencesMsg& next) noexcept {
    LivePreferenceChange c;
    if (!prev) return c;
    const auto before = DesiredBitrateKbps(*prev), after = DesiredBitrateKbps(next);
    if (after != 0 && after != before) c.bitrateKbps = after;
    const bool abrBefore = (prev->flags & net::kPrefFlagAdaptiveBitrate) != 0, abrAfter = (next.flags & net::kPrefFlagAdaptiveBitrate) != 0;
    if (abrBefore != abrAfter) c.adaptiveBitrate = abrAfter ? 1 : 0;
    return c;
}

// The Host may only lower its own configured bitrate (R4 rule); 1 Mbps floor.
[[nodiscard]] constexpr std::uint32_t ClampLiveBitrateKbps(std::uint32_t requestedKbps, std::uint32_t hostMaxKbps) noexcept {
    const std::uint32_t cap = std::max<std::uint32_t>(hostMaxKbps, 1000u);
    return std::clamp<std::uint32_t>(requestedKbps, 1000u, cap);
}

// R8.1: at >= 90 fps every frame gets half the bits, so the client may go up to 50 Mbps (still bounded by the
// Host policy max_client_bitrate) even when the Host's 60 fps default is lower. At 60 fps nothing changes.
inline constexpr std::uint32_t kHighFpsBitrateCeilingKbps = 50'000;
[[nodiscard]] constexpr std::uint32_t LiveBitrateCeilingKbps(std::uint32_t hostKbps, std::uint32_t policyMaxKbps,
                                                             std::uint32_t fps) noexcept {
    if (fps < 90) return hostKbps;
    return std::max(hostKbps, std::min(kHighFpsBitrateCeilingKbps, policyMaxKbps));
}

}  // namespace orbit::host
