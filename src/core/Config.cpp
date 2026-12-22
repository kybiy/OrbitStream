#include "core/Config.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <fstream>
#include <sstream>

namespace orbit {
namespace {

std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

bool IsLoopbackLiteral(std::string_view address) {
    return address == "127.0.0.1" || address == "::1" || address == "localhost";
}

}  // namespace

std::string_view ToString(VideoCodec codec) noexcept {
    switch (codec) {
        case VideoCodec::H264: return "h264";
        case VideoCodec::HEVC: return "hevc";
        case VideoCodec::AV1: return "av1";
    }
    return "unknown";
}

std::string_view ToString(EncoderBackend backend) noexcept {
    switch (backend) {
        case EncoderBackend::Auto: return "auto";
        case EncoderBackend::Nvenc: return "nvenc";
        case EncoderBackend::Amf: return "amf";
        case EncoderBackend::QuickSync: return "qsv";
        case EncoderBackend::Software: return "software";
    }
    return "unknown";
}

std::optional<VideoCodec> ParseCodec(std::string_view text) noexcept {
    if (text == "h264") return VideoCodec::H264;
    if (text == "hevc") return VideoCodec::HEVC;
    if (text == "av1") return VideoCodec::AV1;
    return std::nullopt;
}

std::optional<EncoderBackend> ParseEncoderBackend(std::string_view text) noexcept {
    if (text == "auto") return EncoderBackend::Auto;
    if (text == "nvenc") return EncoderBackend::Nvenc;
    if (text == "amf") return EncoderBackend::Amf;
    if (text == "qsv") return EncoderBackend::QuickSync;
    if (text == "software") return EncoderBackend::Software;
    return std::nullopt;
}

std::optional<std::uint32_t> BitratePresetKbps(std::string_view name) noexcept {
    if (name == "low") return 6'000;
    if (name == "medium") return 12'000;
    if (name == "high") return 20'000;
    if (name == "ultra") return 35'000;
    return std::nullopt;
}

Result<std::uint32_t> ParseUInt(std::string_view text, std::uint32_t min, std::uint32_t max) {
    text = Trim(text);
    std::uint32_t value = 0;
    const auto* end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (text.empty() || ec != std::errc{} || ptr != end) {
        return MakeError(ErrorCode::InvalidArgument, std::format("'{}' is not a non-negative integer", text));
    }
    if (value < min || value > max) {
        return MakeError(ErrorCode::InvalidArgument, std::format("{} is outside the allowed range [{}, {}]", value, min, max));
    }
    return value;
}

Result<bool> ParseBool(std::string_view text) {
    text = Trim(text);
    if (text == "true" || text == "1" || text == "yes" || text == "on") return true;
    if (text == "false" || text == "0" || text == "no" || text == "off") return false;
    return MakeError(ErrorCode::InvalidArgument, std::format("'{}' is not a boolean", text));
}

Status VideoConfig::Validate() const {
    if (width < 320 || width > 7680 || height < 240 || height > 4320) {
        return MakeError(ErrorCode::InvalidArgument, std::format("resolution {}x{} is outside 320x240..7680x4320", width, height));
    }
    if (width % 2 != 0 || height % 2 != 0) {
        return MakeError(ErrorCode::InvalidArgument, "width and height must be even (4:2:0 chroma subsampling)");
    }
    if (fps < 1 || fps > 240) return MakeError(ErrorCode::InvalidArgument, "fps must be in 1..240");
    if (bitrateKbps < 500 || bitrateKbps > 150'000) {
        return MakeError(ErrorCode::InvalidArgument, "bitrate must be in 500..150000 kbps");
    }
    if (keyframeIntervalFrames > 3600) {
        return MakeError(ErrorCode::InvalidArgument, "keyframe interval must be 0 (on demand) .. 3600 frames");
    }
    // R9.0: HEVC / AV1 pass (NVENC reports what the GPU lacks). This check still rejected them after R7.0 added both, so
    // every game session negotiated as HEVC / AV1 silently fell back to H.264.
    if (codec != VideoCodec::H264 && codec != VideoCodec::HEVC && codec != VideoCodec::AV1) {
        return MakeError(ErrorCode::NotSupported, "unknown video codec");
    }
    if (encoder != EncoderBackend::Nvenc && encoder != EncoderBackend::Auto) {
        return MakeError(ErrorCode::NotSupported,
                         std::format("encoder backend '{}' is not implemented yet (only nvenc)", ToString(encoder)));
    }
    return Ok();
}

Status HostConfig::Validate() const {
    if (!rendezvousUrl.empty() && (rendezvousUrl.size() > 200 || (rendezvousUrl.rfind("https://", 0) != 0 && rendezvousUrl.rfind("http://", 0) != 0))) {
        return MakeError(ErrorCode::InvalidArgument, "rendezvous_url must be an http(s):// URL (max 200 chars)");
    }
    ORBIT_TRY(video.Validate());
    if (port < 1024) return MakeError(ErrorCode::InvalidArgument, "port must be >= 1024");
    if (!IsLoopbackLiteral(bindAddress)) {
        if (!allowLan || !useTls) {
            return MakeError(ErrorCode::PermissionDenied,
                             std::format("bind address '{}' rejected: LAN streaming requires both allow_lan and TLS encryption.",
                                         bindAddress));
        }
    }
    if (maxAuthFailures < 1 || maxAuthFailures > 100) {
        return MakeError(ErrorCode::InvalidArgument, "max_auth_failures must be in 1..100");
    }
    return Ok();
}

Status ClientConfig::Validate() const {
    if (port < 1024) return MakeError(ErrorCode::InvalidArgument, "port must be >= 1024");
    if (!IsLoopbackLiteral(hostAddress)) {
        if (!useTls || expectedCertFingerprint.empty()) {
            return MakeError(ErrorCode::PermissionDenied,
                             std::format("host '{}' rejected: non-loopback connections require TLS and a pinned certificate fingerprint.",
                                         hostAddress));
        }
    }
    return Ok();
}

Result<KeyValueMap> ParseKeyValueText(std::string_view text) {
    KeyValueMap map;
    std::size_t lineNo = 0;
    while (!text.empty()) {
        ++lineNo;
        const auto nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        if (const auto hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
        line = Trim(line);
        if (line.empty()) continue;
        const auto eq = line.find('=');
        if (eq == std::string_view::npos) {
            return MakeError(ErrorCode::InvalidArgument, std::format("line {}: expected 'key = value'", lineNo));
        }
        const auto key = Trim(line.substr(0, eq));
        const auto value = Trim(line.substr(eq + 1));
        if (key.empty()) return MakeError(ErrorCode::InvalidArgument, std::format("line {}: empty key", lineNo));
        if (key.size() > 64 || value.size() > 256) {
            return MakeError(ErrorCode::InvalidArgument, std::format("line {}: key or value too long", lineNo));
        }
        map.insert_or_assign(std::string(key), std::string(value));
    }
    return map;
}

Result<KeyValueMap> LoadKeyValueFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return MakeError(ErrorCode::IoError, std::format("cannot open config file '{}'", path.string()));
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    if (text.size() > 64 * 1024) return MakeError(ErrorCode::InvalidArgument, "config file larger than 64 KiB");
    return ParseKeyValueText(text);
}

Status ApplyHostSetting(HostConfig& c, std::string_view key, std::string_view value) {
    auto setU = [&](std::uint32_t& field, std::uint32_t mn, std::uint32_t mx) -> Status {
        auto v = ParseUInt(value, mn, mx);
        if (!v) return MakeError(v.error().code, std::format("{}: {}", key, v.error().message));
        field = *v;
        return Ok();
    };
    if (key == "width") return setU(c.video.width, 0, 100'000);
    if (key == "height") return setU(c.video.height, 0, 100'000);
    if (key == "fps") return setU(c.video.fps, 0, 1000);
    if (key == "keyframe_interval") return setU(c.video.keyframeIntervalFrames, 0, 100'000);
    if (key == "capture_cadence") {  // R5.4.1: adaptive (phase-locked, default) | fixed (R5.4)
        if (value == "adaptive" || value == "phase-locked") c.video.phaseLockedCadence = true;
        else if (value == "fixed") c.video.phaseLockedCadence = false;
        else return MakeError(ErrorCode::InvalidArgument, "capture_cadence must be adaptive or fixed");
        return Ok();
    }
    if (key == "wgc_min_update_interval_us") return setU(c.video.wgcMinUpdateIntervalUs, 0, 1'000'000);  // R5.4.3
    if (key == "nvenc_intra_refresh") {  // R5.4.1: experimental, off by default
        auto b = ParseBool(value);
        if (!b) return std::unexpected(b.error());
        c.video.nvencIntraRefresh = *b;
        return Ok();
    }
    if (key == "display") return setU(c.displayIndex, 0, 64);
    if (key == "max_auth_failures") return setU(c.maxAuthFailures, 0, 1000);
    if (key == "auth_lockout_seconds") return setU(c.authLockoutSeconds, 1, 86'400);
    if (key == "bitrate") {
        if (auto preset = BitratePresetKbps(value)) {
            c.video.bitrateKbps = *preset;
            return Ok();
        }
        return setU(c.video.bitrateKbps, 0, 1'000'000);
    }
    if (key == "port") {
        std::uint32_t p = 0;
        ORBIT_TRY(setU(p, 1, 65535));
        c.port = static_cast<std::uint16_t>(p);
        return Ok();
    }
    if (key == "codec") {
        auto codec = ParseCodec(value);
        if (!codec) return MakeError(ErrorCode::InvalidArgument, std::format("unknown codec '{}'", value));
        c.video.codec = *codec;
        return Ok();
    }
    if (key == "encoder") {
        auto enc = ParseEncoderBackend(value);
        if (!enc) return MakeError(ErrorCode::InvalidArgument, std::format("unknown encoder '{}'", value));
        c.video.encoder = *enc;
        return Ok();
    }
    if (key == "cursor") {
        auto b = ParseBool(value);
        if (!b) return std::unexpected(b.error());
        c.video.captureCursor = *b;
        return Ok();
    }
    if (key == "pairing_code_minutes") {
        auto v = ParseUInt(value, 0, 24 * 60);
        if (!v) return std::unexpected(v.error());
        c.pairingCodeMinutes = *v;
        return Ok();
    }
    if (key == "consent_prompt") {
        auto b = ParseBool(value);
        if (!b) return std::unexpected(b.error());
        c.requireConsentPrompt = *b;
        return Ok();
    }
    if (key == "rendezvous_url") {
        c.rendezvousUrl = std::string(value);
        return Ok();
    }
    if (key == "rendezvous_room") {
        c.rendezvousRoom = std::string(value);
        return Ok();
    }
    if (key == "bind") {
        c.bindAddress = std::string(value);
        return Ok();
    }
    if (key == "update_feed_url") {  // R9.0
        if (value.size() > 200) return MakeError(ErrorCode::InvalidArgument, "update_feed_url is too long");
        c.updateFeed = std::string(value);
        return Ok();
    }
    if (key == "update_check_on_start" || key == "mute_host_audio") {  // R9.0
        auto b = ParseBool(value);
        if (!b) return std::unexpected(b.error());
        (key == "mute_host_audio" ? c.muteHostAudio : c.updateCheckOnStart) = *b;
        return Ok();
    }
    // Settings of the R9.0 Desktop mode, removed in R9.1: files written by R9.0 still load.
    if (key == "allow_desktop_mode" || key == "clipboard_desktop" || key == "clipboard_game" || key == "audio_endpoint") return Ok();
    if (key == "allow_lan" || key == "tls" || key == "desktop_diagnostic" || key == "allow_input") {
        auto b = ParseBool(value);
        if (!b) return std::unexpected(b.error());
        if (key == "allow_lan") c.allowLan = *b;
        else if (key == "tls") c.useTls = *b;
        else if (key == "desktop_diagnostic") c.desktopDiagnostic = *b;
        else c.allowRemoteInput = *b;
        return Ok();
    }
    if (key == "udp_media" || key == "udp_fec" || key == "udp_nack") {  // R5.3 UDP media; R5.4 FEC / NACK switches
        auto b = ParseBool(value);
        if (!b) return std::unexpected(b.error());
        if (key == "udp_media") c.udpMedia = *b;
        else if (key == "udp_fec") c.udpFec = *b;
        else c.udpNack = *b;
        return Ok();
    }
    if (key == "lang" || key == "language") {
        auto lang = ParseLanguage(value);
        if (!lang) return MakeError(ErrorCode::InvalidArgument, std::format("unknown language '{}' (use en or pt-BR)", value));
        c.language = *lang;
        return Ok();
    }
    if (key == "allow_display_switch") {
        auto b = ParseBool(value);
        if (!b) return std::unexpected(b.error());
        c.allowRemoteDisplaySwitch = *b;
        return Ok();
    }
    if (key == "auto_restore_display") {
        auto b = ParseBool(value);
        if (!b) return std::unexpected(b.error());
        c.autoRestoreDisplay = *b;
        return Ok();
    }
    if (key == "display_match_mode") {
        if (value == "preserve-host" || value == "preserve" || value == "0") c.displayMatchMode = 0;
        else if (value == "match-client" || value == "match" || value == "1") c.displayMatchMode = 1;
        else if (value == "automatic" || value == "auto" || value == "2") c.displayMatchMode = 2;
        else return MakeError(ErrorCode::InvalidArgument, std::format("unknown display_match_mode '{}'", value));
        return Ok();
    }
    if (key == "max_client_width") return setU(c.maxClientWidth, 640, 7680);
    if (key == "max_client_height") return setU(c.maxClientHeight, 360, 4320);
    if (key == "max_client_fps") return setU(c.maxClientFps, 24, 240);
    if (key == "max_client_bitrate") return setU(c.maxClientBitrateKbps, 1000, 150'000);
    if (key == "display_grace_seconds") return setU(c.displayReconnectGraceSeconds, 0, 120);
    if (key == "local_mouse_cooldown_ms") return setU(c.localMouseCooldownMs, 500, 30'000);  // R9.1
    if (key == "local_mouse_priority") {
        auto b = ParseBool(value);
        if (!b) return std::unexpected(b.error());
        c.localMousePriority = *b;
        return Ok();
    }
    if (key == "local_input_priority") {
        if (value == "manual-only" || value == "0") c.localInputPriorityMode = 0;
        else if (value == "suspend-on-local" || value == "1") c.localInputPriorityMode = 1;
        else if (value == "lock-on-local" || value == "2") c.localInputPriorityMode = 2;
        else return MakeError(ErrorCode::InvalidArgument, std::format("unknown local_input_priority '{}'", value));
        return Ok();
    }
    if (key == "emergency_lock_shortcut") {
        if (value == "ctrl+alt+f12" || value == "0") c.emergencyLockShortcut = 0;
        else if (value == "ctrl+alt+f11" || value == "1") c.emergencyLockShortcut = 1;
        else if (value == "ctrl+shift+f12" || value == "2") c.emergencyLockShortcut = 2;
        else return MakeError(ErrorCode::InvalidArgument, std::format("unknown emergency_lock_shortcut '{}'", value));
        return Ok();
    }
    return MakeError(ErrorCode::InvalidArgument, std::format("unknown host setting '{}'", key));
}

Status ApplyClientSetting(ClientConfig& c, std::string_view key, std::string_view value) {
    if (key == "host") {
        c.hostAddress = std::string(value);
        return Ok();
    }
    if (key == "port") {
        auto v = ParseUInt(value, 1, 65535);
        if (!v) return std::unexpected(v.error());
        c.port = static_cast<std::uint16_t>(*v);
        return Ok();
    }
    if (key == "fullscreen" || key == "overlay" || key == "tls") {
        auto b = ParseBool(value);
        if (!b) return std::unexpected(b.error());
        if (key == "fullscreen") c.startFullscreen = *b;
        else if (key == "overlay") c.showOverlay = *b;
        else c.useTls = *b;
        return Ok();
    }
    if (key == "fingerprint") {
        c.expectedCertFingerprint = std::string(value);
        return Ok();
    }
    if (key == "lang" || key == "language") {
        auto lang = ParseLanguage(value);
        if (!lang) return MakeError(ErrorCode::InvalidArgument, std::format("unknown language '{}' (use en or pt-BR)", value));
        c.language = *lang;
        return Ok();
    }
    return MakeError(ErrorCode::InvalidArgument, std::format("unknown client setting '{}'", key));
}

}  // namespace orbit

namespace orbit {

VideoConfig LimitVideoConfig(const VideoConfig& host, std::uint32_t maxWidth, std::uint32_t maxHeight,
                             std::uint32_t maxFps, std::uint32_t maxBitrateKbps) {
    VideoConfig v = host;
    double scale = 1.0;
    if (maxWidth && v.width > maxWidth) scale = std::min(scale, static_cast<double>(maxWidth) / v.width);
    if (maxHeight && v.height > maxHeight) scale = std::min(scale, static_cast<double>(maxHeight) / v.height);
    if (scale < 1.0) {
        v.width = std::max<std::uint32_t>(2, static_cast<std::uint32_t>(v.width * scale) & ~1u);
        v.height = std::max<std::uint32_t>(2, static_cast<std::uint32_t>(v.height * scale) & ~1u);
    }
    if (maxFps && v.fps > maxFps) v.fps = maxFps;
    if (maxBitrateKbps && v.bitrateKbps > maxBitrateKbps) v.bitrateKbps = maxBitrateKbps;
    return v;
}

}  // namespace orbit
