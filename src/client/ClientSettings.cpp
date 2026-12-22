#include "client/ClientSettings.h"

#include "network/Protocol.h"

#include <windows.h>

#include <algorithm>
#include <charconv>
#include <format>
#include <fstream>
#include <sstream>

namespace orbit::client {
namespace {

std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

template <typename F>
void ForEachLine(std::string_view text, F&& f) {
    while (!text.empty()) {
        const auto nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        line = Trim(line);
        if (line.empty() || line.front() == '#') continue;
        f(line);
    }
}

std::optional<std::uint32_t> U32(std::string_view v, std::uint32_t lo, std::uint32_t hi) {
    std::uint32_t out = 0;
    const auto r = std::from_chars(v.data(), v.data() + v.size(), out);
    if (r.ec != std::errc{} || r.ptr != v.data() + v.size() || out < lo || out > hi) return std::nullopt;
    return out;
}

std::optional<bool> Bool(std::string_view v) {
    if (v == "true" || v == "1" || v == "yes") return true;
    if (v == "false" || v == "0" || v == "no") return false;
    return std::nullopt;
}

bool ValidId(std::string_view id) {
    if (id.empty() || id.size() > 64) return false;
    return std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    });
}

bool ValidAddress(std::string_view a) {
    if (a.empty() || a.size() > 253) return false;
    return std::all_of(a.begin(), a.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == ':';
    });
}

std::string ReadAll(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string s = ss.str();
    if (s.size() > 1024 * 1024) s.clear();  // refuse absurd files
    return s;
}

}  // namespace

std::string SerializeSettings(const ClientSettings& s) {
    std::string o = "# OrbitStream Client preferences (no secrets are stored here)\n";
    o += std::format("language = {}\n", s.language ? std::string(LanguageCode(*s.language)) : std::string("auto"));
    o += std::format("theme = {}\n", s.theme == ThemeChoice::Light ? "light" : "dark");
    o += std::format("accent = {}\n", s.accent);
    o += std::format("reduced_motion = {}\n", s.reducedMotion);
    o += std::format("stats_overlay = {}\n", s.showStatsOverlay);
    o += std::format("sidebar_collapsed = {}\n", s.sidebarCollapsed);
    static constexpr const char* kProfiles[] = {"auto", "compatibility", "balanced", "custom", "high-quality", "competitive"};
    const int pIdx = std::clamp(static_cast<int>(s.profile), 0, 5);
    o += std::format("profile = {}\n", kProfiles[pIdx]);
    o += std::format("custom_width = {}\ncustom_height = {}\ncustom_fps = {}\ncustom_bitrate_kbps = {}\n", s.customWidth,
                     s.customHeight, s.customFps, s.customBitrateKbps);
    o += std::format("target_fps = {}\n", s.targetFps);
    o += std::format("decoder = {}\n", s.decoder == DecoderChoice::Software ? "software" : "auto");
    {
        static constexpr const char* kCodecKeys[] = {"auto", "h264", "hevc", "av1"};
        o += std::format("video_codec = {}\n", kCodecKeys[static_cast<int>(s.codecPreference) & 3]);
    }
    static constexpr const char* kShortcuts[] = {"ctrl+shift+o", "ctrl+alt+o", "f1"};
    o += std::format("overlay_shortcut = {}\n", kShortcuts[static_cast<int>(s.overlayShortcut)]);
    o += std::format("volume = {}\nmuted = {}\n", s.volumePercent, s.muted);
    o += std::format("presentation_mode = {}\n", ToString(s.presentationMode));
    o += std::format("use_client_display_resolution = {}\n", s.useClientDisplayResolution);
    o += std::format("request_host_display_match = {}\n", s.requestHostDisplayMatch);
    o += std::format("adaptive_bitrate = {}\n", s.adaptiveBitrate);
    o += std::format("low_latency_pacing = {}\n", s.lowLatencyPacing);
    o += std::format("advanced_stats_overlay = {}\n", s.advancedStatsOverlay);
    o += std::format("auto_fullscreen = {}\n", s.autoFullscreen);
    o += std::format("prefer_udp_transport = {}\n", s.preferUdpTransport);
    o += std::format("gamepad_enabled = {}\n", s.gamepadEnabled);
    o += std::format("auto_reconnect = {}\n", s.autoReconnect);
    o += std::format("update_feed_url = {}\nupdate_check_on_start = {}\n", s.updateFeed, s.updateCheckOnStart);
    o += std::format("gamepad_deadzone_percent = {}\n", s.gamepadDeadzonePercent);
    static constexpr const char* kFsShortcuts[] = {"alt+enter", "f11", "ctrl+alt+f"};
    o += std::format("fullscreen_shortcut = {}\n", kFsShortcuts[std::clamp(static_cast<int>(s.fullscreenShortcut), 0, 2)]);
    return o;
}

std::uint32_t RequestedFps(const ClientSettings& s) noexcept {
    switch (s.profile) {
        case ProfileChoice::Compatibility: return 30;
        case ProfileChoice::Competitive: return 120;
        case ProfileChoice::Custom: return s.customFps;
        default: return s.targetFps;
    }
}

ClientSettings ParseSettings(std::string_view text) {
    ClientSettings s;
    ForEachLine(text, [&](std::string_view line) {
        const auto eq = line.find('=');
        if (eq == std::string_view::npos) return;
        const auto k = Trim(line.substr(0, eq));
        const auto v = Trim(line.substr(eq + 1));
        if (k == "language") {
            if (v == "auto") s.language.reset();
            else if (auto l = ParseLanguage(v)) s.language = *l;
        } else if (k == "theme") {
            if (v == "light") s.theme = ThemeChoice::Light;
            else if (v == "dark") s.theme = ThemeChoice::Dark;
        } else if (k == "accent") {
            if (auto n = U32(v, 0, 3)) s.accent = static_cast<int>(*n);
        } else if (k == "reduced_motion") {
            if (auto b = Bool(v)) s.reducedMotion = *b;
        } else if (k == "stats_overlay") {
            if (auto b = Bool(v)) s.showStatsOverlay = *b;
        } else if (k == "sidebar_collapsed") {
            if (auto b = Bool(v)) s.sidebarCollapsed = *b;
        } else if (k == "profile") {
            if (v == "auto") s.profile = ProfileChoice::Auto;
            else if (v == "compatibility") s.profile = ProfileChoice::Compatibility;
            else if (v == "balanced") s.profile = ProfileChoice::Balanced;
            else if (v == "custom") s.profile = ProfileChoice::Custom;
            else if (v == "high-quality") s.profile = ProfileChoice::HighQuality;
            else if (v == "competitive") s.profile = ProfileChoice::Competitive;
        } else if (k == "custom_width") {
            if (auto n = U32(v, 640, 7680)) s.customWidth = *n & ~1u;
        } else if (k == "custom_height") {
            if (auto n = U32(v, 360, 4320)) s.customHeight = *n & ~1u;
        } else if (k == "custom_fps") {
            if (auto n = U32(v, 24, 240)) s.customFps = *n;
        } else if (k == "target_fps") {
            if (auto n = U32(v, 60, 120); n && (*n == 60 || *n == 90 || *n == 120)) s.targetFps = *n;
        } else if (k == "custom_bitrate_kbps") {
            if (auto n = U32(v, 1000, 150000)) s.customBitrateKbps = *n;
        } else if (k == "video_codec") {
            s.codecPreference = v == "h264" ? CodecPreference::H264 : v == "hevc" ? CodecPreference::HEVC : v == "av1" ? CodecPreference::AV1 : CodecPreference::Auto;
        } else if (k == "decoder") {
            s.decoder = v == "software" ? DecoderChoice::Software : DecoderChoice::Auto;
        } else if (k == "overlay_shortcut") {
            if (v == "ctrl+shift+o") s.overlayShortcut = OverlayShortcut::CtrlShiftO;
            else if (v == "ctrl+alt+o") s.overlayShortcut = OverlayShortcut::CtrlAltO;
            else if (v == "f1") s.overlayShortcut = OverlayShortcut::F1;
        } else if (k == "volume") {
            if (auto n = U32(v, 0, 100)) s.volumePercent = static_cast<int>(*n);
        } else if (k == "muted") {
            if (auto b = Bool(v)) s.muted = *b;
        } else if (k == "presentation_mode") {
            if (v == "fill-screen") s.presentationMode = PresentationMode::FillScreen;
            else if (v == "stretch") s.presentationMode = PresentationMode::Stretch;
            else s.presentationMode = PresentationMode::NativeFit;
        } else if (k == "use_client_display_resolution") {
            if (auto b = Bool(v)) s.useClientDisplayResolution = *b;
        } else if (k == "request_host_display_match") {
            if (auto b = Bool(v)) s.requestHostDisplayMatch = *b;
        } else if (k == "adaptive_bitrate") {
            if (auto b = Bool(v)) s.adaptiveBitrate = *b;
        } else if (k == "low_latency_pacing") {
            if (auto b = Bool(v)) s.lowLatencyPacing = *b;
        } else if (k == "advanced_stats_overlay") {
            if (auto b = Bool(v)) s.advancedStatsOverlay = *b;
        } else if (k == "prefer_udp_transport") {
            if (auto b = Bool(v)) s.preferUdpTransport = *b;
        } else if (k == "gamepad_enabled") {
            if (auto b = Bool(v)) s.gamepadEnabled = *b;
        } else if (k == "update_feed_url") {
            if (v.size() <= 200) s.updateFeed = std::string(v);
        } else if (k == "update_check_on_start") {
            if (auto b = Bool(v)) s.updateCheckOnStart = *b;
        } else if (k == "auto_reconnect") {
            if (auto b = Bool(v)) s.autoReconnect = *b;
        } else if (k == "gamepad_deadzone_percent") {
            if (auto n = U32(v, 0, 50)) s.gamepadDeadzonePercent = static_cast<int>(*n);
        } else if (k == "auto_fullscreen") {
            if (auto b = Bool(v)) s.autoFullscreen = *b;
        } else if (k == "fullscreen_shortcut") {
            if (v == "f11") s.fullscreenShortcut = FullscreenShortcut::F11Only;
            else if (v == "ctrl+alt+f") s.fullscreenShortcut = FullscreenShortcut::CtrlAltF;
            else s.fullscreenShortcut = FullscreenShortcut::AltEnterAndF11;
        }
    });
    return s;
}

HostHistory* ClientHistory::Find(std::string_view address, std::uint16_t port) {
    for (auto& h : hosts) {
        if (h.address == address && h.port == port) return &h;
    }
    return nullptr;
}

const HostHistory* ClientHistory::Find(std::string_view address, std::uint16_t port) const {
    for (const auto& h : hosts) {
        if (h.address == address && h.port == port) return &h;
    }
    return nullptr;
}

void ClientHistory::MarkConnected(std::string_view address, std::uint16_t port, std::int64_t nowUnix) {
    if (!ValidAddress(address)) return;
    HostHistory* h = Find(address, port);
    if (!h) {
        hosts.push_back({std::string(address), port, 0, {}});
        h = &hosts.back();
    }
    h->lastConnectedUnix = nowUnix;
}

void ClientHistory::MarkPlayed(std::string_view address, std::uint16_t port, std::string_view gameId) {
    if (!ValidId(gameId)) return;
    HostHistory* h = Find(address, port);
    if (!h) return;
    std::erase(h->recentGames, std::string(gameId));
    h->recentGames.insert(h->recentGames.begin(), std::string(gameId));
    if (h->recentGames.size() > 8) h->recentGames.resize(8);
}

void ClientHistory::Forget(std::string_view address, std::uint16_t port) {
    std::erase_if(hosts, [&](const HostHistory& h) { return h.address == address && h.port == port; });
}

std::string SerializeHistory(const ClientHistory& hist) {
    std::string o = "# OrbitStream Client local history: host | port | last connection (unix) | recent game ids\n";
    for (const auto& h : hist.hosts) {
        o += std::format("{}|{}|{}|", h.address, h.port, h.lastConnectedUnix);
        for (std::size_t i = 0; i < h.recentGames.size(); ++i) o += (i ? "," : "") + h.recentGames[i];
        o += '\n';
    }
    return o;
}

ClientHistory ParseHistory(std::string_view text) {
    ClientHistory hist;
    ForEachLine(text, [&](std::string_view line) {
        std::vector<std::string_view> parts;
        while (true) {
            const auto bar = line.find('|');
            parts.push_back(line.substr(0, bar));
            if (bar == std::string_view::npos) break;
            line = line.substr(bar + 1);
        }
        if (parts.size() != 4 || !ValidAddress(parts[0]) || hist.hosts.size() >= 64) return;
        auto port = U32(parts[1], 1, 65535);
        std::int64_t last = 0;
        const auto r = std::from_chars(parts[2].data(), parts[2].data() + parts[2].size(), last);
        if (!port || r.ec != std::errc{} || last < 0) return;
        HostHistory h{std::string(parts[0]), static_cast<std::uint16_t>(*port), last, {}};
        std::string_view games = parts[3];
        while (!games.empty() && h.recentGames.size() < 8) {
            const auto c = games.find(',');
            const auto id = games.substr(0, c);
            if (ValidId(id)) h.recentGames.emplace_back(id);
            games = c == std::string_view::npos ? std::string_view{} : games.substr(c + 1);
        }
        hist.hosts.push_back(std::move(h));
    });
    return hist;
}

Status WriteFileAtomically(const std::filesystem::path& file, std::string_view content) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    auto tmp = file;
    tmp += L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return MakeError(ErrorCode::IoError, std::format("cannot write {}", tmp.string()));
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!out) return MakeError(ErrorCode::IoError, std::format("cannot write {}", tmp.string()));
    }
    if (!::MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return MakeError(ErrorCode::IoError, std::format("cannot replace {} (error {})", file.string(), ::GetLastError()));
    }
    return Ok();
}

ClientSettings LoadClientSettings(const std::filesystem::path& file) { return ParseSettings(ReadAll(file)); }
Status SaveClientSettings(const std::filesystem::path& file, const ClientSettings& s) {
    return WriteFileAtomically(file, SerializeSettings(s));
}
ClientHistory LoadClientHistory(const std::filesystem::path& file) { return ParseHistory(ReadAll(file)); }
Status SaveClientHistory(const std::filesystem::path& file, const ClientHistory& h) {
    return WriteFileAtomically(file, SerializeHistory(h));
}

}  // namespace orbit::client

namespace orbit::client {

std::uint8_t PreferenceFlags(const ClientSettings& s) {
    std::uint8_t f = 0;
    if (s.requestHostDisplayMatch) f |= net::kPrefFlagMatchHostDisplay;
    if (s.adaptiveBitrate) f |= net::kPrefFlagAdaptiveBitrate;
    if (s.lowLatencyPacing) f |= net::kPrefFlagLowLatencyPacing;
    if (s.useClientDisplayResolution) f |= net::kPrefFlagUseClientNative;
    if (s.preferUdpTransport) f |= net::kPrefFlagUdpMedia | net::kPrefFlagUdpV2;
    if (s.gamepadEnabled) f |= net::kPrefFlagGamepad;
    return f;
}

}  // namespace orbit::client
