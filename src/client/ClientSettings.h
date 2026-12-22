#pragma once

// R4 client preferences and local history (no secrets: credentials stay DPAPI-protected in
// trusted_hosts.conf). Stored as "key = value" text in %LOCALAPPDATA%\OrbitStream.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/CodecNegotiation.h"
#include "core/Geometry.h"
#include "core/Locale.h"
#include "core/Result.h"

namespace orbit::client {

enum class ThemeChoice : std::uint8_t { Dark = 0, Light = 1 };
enum class ProfileChoice : std::uint8_t {
    Auto = 0,
    Compatibility = 1,
    Balanced = 2,
    Custom = 3,
    HighQuality = 4,
    Competitive = 5,
};
enum class DecoderChoice : std::uint8_t { Auto = 0, Software = 1 };
enum class OverlayShortcut : std::uint8_t { CtrlShiftO = 0, CtrlAltO = 1, F1 = 2 };
enum class FullscreenShortcut : std::uint8_t { AltEnterAndF11 = 0, F11Only = 1, CtrlAltF = 2 };

struct ClientSettings {
    std::optional<Language> language;  // unset = Windows UI language
    ThemeChoice theme = ThemeChoice::Dark;
    int accent = 1;                    // ui::Accent (Client default: Teal)
    bool reducedMotion = false;
    bool showStatsOverlay = false;     // compact statistics strip while streaming
    bool sidebarCollapsed = false;
    ProfileChoice profile = ProfileChoice::Auto;
    std::uint32_t customWidth = 1920, customHeight = 1080, customFps = 60, customBitrateKbps = 20000;
    std::uint32_t targetFps = 60;      // R8.1 (key target_fps): 60, 90 or 120; profiles with a fixed rate ignore it
    DecoderChoice decoder = DecoderChoice::Auto;
    CodecPreference codecPreference = CodecPreference::Auto;  // R7.0 (key video_codec: auto, h264, hevc, av1)
    OverlayShortcut overlayShortcut = OverlayShortcut::CtrlShiftO;
    int volumePercent = 100;
    bool muted = false;

    // R4.3 True fullscreen, presentation mode & adaptive streaming preferences:
    PresentationMode presentationMode = PresentationMode::NativeFit;
    bool useClientDisplayResolution = true;
    bool requestHostDisplayMatch = false;
    bool adaptiveBitrate = false;
    bool lowLatencyPacing = false;
    bool advancedStatsOverlay = false;
    bool autoFullscreen = true;  // R4.3.2: enter borderless fullscreen automatically when streaming starts
    FullscreenShortcut fullscreenShortcut = FullscreenShortcut::AltEnterAndF11;
    bool preferUdpTransport = true;  // R6.0 default (R5.3 opt-in): encrypted UDP media when the host offers it, TCP-TLS fallback; false forces TCP-TLS
    bool gamepadEnabled = true;       // R6.0: forward XInput controllers (Host injects them through ViGEmBus)
    bool autoReconnect = true;        // R7.0: reconnect and resume the game after an unexpected network drop
    std::string updateFeed;           // R9.0: owner/repo or https URL (empty = built in)
    bool updateCheckOnStart = false;  // R9.0
    int gamepadDeadzonePercent = 0;   // R6.0: radial stick deadzone 0..50 (0 = exact pass-through; games apply theirs)

    friend bool operator==(const ClientSettings&, const ClientSettings&) = default;
};

// R8.1: the frame rate this Client asks the Host for (Compatibility 30, Competitive 120, Custom its own value).
[[nodiscard]] std::uint32_t RequestedFps(const ClientSettings& s) noexcept;

[[nodiscard]] std::string SerializeSettings(const ClientSettings& s);
// Unknown keys are ignored (forward compatible); invalid values keep the default.
[[nodiscard]] ClientSettings ParseSettings(std::string_view text);
// R6.0: ClientPreferences flags derived from the settings (UDP-GCM on unless prefer_udp_transport = false).
[[nodiscard]] std::uint8_t PreferenceFlags(const ClientSettings& s);

// Per host: last connection and recently played games (ids from the host's catalog).
struct HostHistory {
    std::string address;
    std::uint16_t port = 0;
    std::int64_t lastConnectedUnix = 0;
    std::vector<std::string> recentGames;  // most recent first, at most 8
};

struct ClientHistory {
    std::vector<HostHistory> hosts;
    [[nodiscard]] HostHistory* Find(std::string_view address, std::uint16_t port);
    [[nodiscard]] const HostHistory* Find(std::string_view address, std::uint16_t port) const;
    void MarkConnected(std::string_view address, std::uint16_t port, std::int64_t nowUnix);
    void MarkPlayed(std::string_view address, std::uint16_t port, std::string_view gameId);
    void Forget(std::string_view address, std::uint16_t port);
};

[[nodiscard]] std::string SerializeHistory(const ClientHistory& h);
[[nodiscard]] ClientHistory ParseHistory(std::string_view text);

// File helpers (atomic replace). `dir` defaults to %LOCALAPPDATA%\OrbitStream when empty.
[[nodiscard]] ClientSettings LoadClientSettings(const std::filesystem::path& file);
[[nodiscard]] Status SaveClientSettings(const std::filesystem::path& file, const ClientSettings& s);
[[nodiscard]] ClientHistory LoadClientHistory(const std::filesystem::path& file);
[[nodiscard]] Status SaveClientHistory(const std::filesystem::path& file, const ClientHistory& h);
[[nodiscard]] Status WriteFileAtomically(const std::filesystem::path& file, std::string_view content);

}  // namespace orbit::client
