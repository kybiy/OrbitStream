#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "core/Locale.h"
#include "core/Result.h"

namespace orbit {

enum class VideoCodec : std::uint8_t { H264 = 1, HEVC = 2, AV1 = 3 };
enum class EncoderBackend : std::uint8_t { Auto, Nvenc, Amf, QuickSync, Software };

[[nodiscard]] std::string_view ToString(VideoCodec codec) noexcept;
[[nodiscard]] std::string_view ToString(EncoderBackend backend) noexcept;
[[nodiscard]] std::optional<VideoCodec> ParseCodec(std::string_view text) noexcept;
[[nodiscard]] std::optional<EncoderBackend> ParseEncoderBackend(std::string_view text) noexcept;

// Named bitrate presets (kbps) — sized for H.264 at 1080p60 on a wired LAN.
[[nodiscard]] std::optional<std::uint32_t> BitratePresetKbps(std::string_view name) noexcept;

struct VideoConfig {
    std::uint32_t width = 1920;
    std::uint32_t height = 1080;
    std::uint32_t fps = 60;
    std::uint32_t bitrateKbps = 20'000;
    std::uint32_t keyframeIntervalFrames = 0;  // 0 = infinite GOP, keyframes on demand only
    VideoCodec codec = VideoCodec::H264;
    EncoderBackend encoder = EncoderBackend::Nvenc;
    bool captureCursor = true;
    // R5.4.1: game-window capture cadence. true = phase-locked to the game's frame arrivals (default);
    // false = R5.4 fixed tick (config: capture_cadence = fixed).
    bool phaseLockedCadence = true;
    // R5.4.1: NVENC periodic intra-refresh. OFF by default: not verified on the Ivy Bridge DXVA H.264 decoder
    // (config: nvenc_intra_refresh = true). IDRs on request keep working either way.
    bool nvencIntraRefresh = false;
    // R5.4.3: Windows.Graphics.Capture minimum update interval in microseconds. Windows defaults to 16 ms, which on a
    // 220 Hz desktop delivers every 4th refresh (18.18 ms = 55 fps). 1000 = take every refresh; 0 = Windows default
    // (config: wgc_min_update_interval_us).
    std::uint32_t wgcMinUpdateIntervalUs = 1000;

    [[nodiscard]] Status Validate() const;
};

struct HostConfig {
    VideoConfig video;
    std::uint32_t displayIndex = 0;  // index into the enumerated outputs (all adapters)
    std::string bindAddress = "127.0.0.1";
    std::string rendezvousUrl;  // R8.0 Mode B (optional): https://….workers.dev ; empty = Mode A (copy/paste)
    std::string rendezvousRoom;  // R8.1: this Host's persistent Mode B room, created with the first code
    std::uint16_t port = 47900;
    bool requireConsentPrompt = true;
    std::uint32_t maxAuthFailures = 5;
    std::uint32_t authLockoutSeconds = 60;
    bool allowLan = false;           // explicit local activation required for non-loopback bind
    bool useTls = true;              // default on (R3); required whenever allowLan is true
    bool desktopDiagnostic = false;  // explicit diagnostic mode (R1); false = game-only mode
    // R9.0
    bool muteHostAudio = false;      // mute_host_audio: silence the Host speakers while a game is streamed
    std::string updateFeed;          // update_feed_url: owner/repo or https URL (empty = built in)
    bool updateCheckOnStart = false; // update_check_on_start
    bool allowRemoteInput = false;   // explicit local opt-in required before delivering remote input
    std::uint32_t pairingCodeMinutes = 10;  // a pairing code expires (0 = while the host runs)
    std::optional<Language> language;       // unset = auto-detect OS UI language

    // R4.3 Host display matching & client negotiation policy (physical switching OFF by default).
    bool allowRemoteDisplaySwitch = false;
    std::uint8_t displayMatchMode = 0;      // 0 = preserve-host, 1 = match-client, 2 = automatic
    bool autoRestoreDisplay = true;
    std::uint32_t maxClientWidth = 3840;
    std::uint32_t maxClientHeight = 2160;
    std::uint32_t maxClientFps = 120;
    std::uint32_t maxClientBitrateKbps = 50'000;
    std::uint32_t displayReconnectGraceSeconds = 20;

    // R4.3.2 Host input priority & emergency remote-input lock shortcut:
    // localInputPriorityMode: 0 = manual-only, 1 = suspend-on-local, 2 = lock-on-local
    // emergencyLockShortcut:  Ctrl+Shift+F12 always works (R9.1); 0 / 1 keep ctrl+alt+f12 / ctrl+alt+f11 beside it, 2 = only it
    std::uint8_t localInputPriorityMode = 0;
    // R9.1 local_mouse_priority: physical use of the Host mouse pauses the remote mouse and keyboard (not the gamepad) until
    // local_mouse_cooldown_ms after the last movement.
    bool localMousePriority = true;
    std::uint32_t localMouseCooldownMs = 3000;
    std::uint8_t emergencyLockShortcut = 2;

    // R5.3 experimental encrypted UDP media (AES-256-GCM) offered over TLS; TCP-TLS stays the fallback.
    bool udpMedia = true;
    bool udpFec = true;   // R5.4: adaptive XOR parity on UDP video (v2 clients only)
    bool udpNack = true;  // R5.4: selective retransmission of NACKed video fragments (v2 clients only)
    // R7.0 self-healing UDP: after a fallback to TCP-TLS the Host re-offers UDP (fresh key) after
    // initial, 2x initial, ... capped at max, while the client still prefers UDP (not persisted; tests shorten it).
    std::uint32_t udpReprobeInitialMs = 20'000;
    std::uint32_t udpReprobeMaxMs = 60'000;

    [[nodiscard]] Status Validate() const;
};

// R4: applies a client's limits (0 = none) to the host video settings. Limits can only lower
// resolution/FPS/bitrate; the host aspect ratio is kept and dimensions stay even.
[[nodiscard]] VideoConfig LimitVideoConfig(const VideoConfig& host, std::uint32_t maxWidth, std::uint32_t maxHeight,
                                           std::uint32_t maxFps, std::uint32_t maxBitrateKbps);

struct ClientConfig {
    std::string hostAddress = "127.0.0.1";
    std::uint16_t port = 47900;
    bool startFullscreen = false;
    bool showOverlay = true;
    bool useTls = true;  // default on (R3)
    std::string expectedCertFingerprint;  // 64-hex SHA-256; mandatory for non-loopback
    std::optional<Language> language;     // unset = auto-detect OS UI language

    [[nodiscard]] Status Validate() const;
};

// Minimal "key = value" configuration file reader ('#' starts a comment).
// Unknown keys are reported as errors so typos are not silently ignored.
using KeyValueMap = std::map<std::string, std::string, std::less<>>;
[[nodiscard]] Result<KeyValueMap> ParseKeyValueText(std::string_view text);
[[nodiscard]] Result<KeyValueMap> LoadKeyValueFile(const std::filesystem::path& path);

[[nodiscard]] Status ApplyHostSetting(HostConfig& config, std::string_view key, std::string_view value);
[[nodiscard]] Status ApplyClientSetting(ClientConfig& config, std::string_view key, std::string_view value);

[[nodiscard]] Result<std::uint32_t> ParseUInt(std::string_view text, std::uint32_t min, std::uint32_t max);
[[nodiscard]] Result<bool> ParseBool(std::string_view text);

}  // namespace orbit
