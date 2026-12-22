#pragma once

#include <cstdint>

namespace orbit::net {

// R7.0 self-healing UDP thresholds, shared by the Client, the Host and the tests.
// R5.3–R6.0 fell back after 2 s (client) / 3 s (host) of UDP silence, so a 2–3 s Tailscale/ISP blip
// dropped the session to TCP-TLS for good. The silence thresholds are now above such blips; a dead
// UDP path is still detected in under 6 s, and video-stalled stays armed for frozen video.
inline constexpr std::int64_t kClientUdpSilenceUs = 4'500'000;
inline constexpr std::int64_t kHostUdpSilenceUs = 5'500'000;
// Host video-liveness window (frames sent on UDP, client reports 0 received fps): above the silence
// threshold, so a blip that ends in time never trips it.
inline constexpr std::int64_t kHostVideoStallWindowUs = 6'000'000;
// A Host re-probe that got no answer from the client gives up after this (media never left TCP-TLS).
inline constexpr std::int64_t kReprobeAnswerTimeoutUs = 10'000'000;

}  // namespace orbit::net
