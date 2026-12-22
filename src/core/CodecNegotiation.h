#pragma once
// R7.0: video codec auto-negotiation (H.264 / HEVC / AV1).
//
// Wire handshake (backward-compatible, no change for legacy peers):
//   1. An R7.0 Client sets kPrefFlagCodecCaps in ClientPreferences (preferredCodec stays H.264-safe, so a
//      pre-R7.0 Host keeps streaming H.264 exactly as before).
//   2. Only an R7.0 Host answers with CodecCaps{its NVENC encode mask} (sent to flagged clients only, so a
//      pre-R7.0 Client never receives the new message type).
//   3. The Client replies with CodecCaps{its HARDWARE decode mask, preference}.
//   4. At launch the Host picks SelectCodec(host, client, preference) and announces it in StreamConfig.codec.
#include <cstdint>
#include <string>
#include <string_view>

#include "core/Config.h"

namespace orbit {

inline constexpr std::uint8_t kCodecMaskH264 = 1u << 0;
inline constexpr std::uint8_t kCodecMaskHevc = 1u << 1;
inline constexpr std::uint8_t kCodecMaskAv1 = 1u << 2;
inline constexpr std::uint8_t kCodecMaskAll = kCodecMaskH264 | kCodecMaskHevc | kCodecMaskAv1;

// Client setting "Codec de vídeo". Values are the wire values of CodecCapsMsg::preference.
enum class CodecPreference : std::uint8_t { Auto = 0, H264 = 1, HEVC = 2, AV1 = 3 };

[[nodiscard]] constexpr std::uint8_t CodecMaskBit(VideoCodec c) noexcept {
    return c == VideoCodec::HEVC ? kCodecMaskHevc : c == VideoCodec::AV1 ? kCodecMaskAv1 : kCodecMaskH264;
}

[[nodiscard]] constexpr std::string_view CodecDisplayName(VideoCodec c) noexcept {
    return c == VideoCodec::HEVC ? "HEVC" : c == VideoCodec::AV1 ? "AV1" : "H.264";
}

struct CodecChoice {
    VideoCodec codec = VideoCodec::H264;
    bool overrideFellBack = false;  // an explicit choice was not mutually supported: H.264 instead
    std::string reason;             // log text, no secrets
};

// Auto: AV1 > HEVC > H.264 by mutual support. Explicit HEVC / AV1 without mutual support -> H.264 (+ reason).
// H.264 is the universal baseline (every NVENC GPU encodes it; every Client decodes it, in software if needed).
[[nodiscard]] inline CodecChoice SelectCodec(std::uint8_t hostEncodeMask, std::uint8_t clientDecodeMask,
                                             CodecPreference pref) {
    const std::uint8_t mutual = static_cast<std::uint8_t>((hostEncodeMask & clientDecodeMask) | kCodecMaskH264);
    CodecChoice c;
    if (pref == CodecPreference::Auto) {
        c.codec = (mutual & kCodecMaskAv1) ? VideoCodec::AV1 : (mutual & kCodecMaskHevc) ? VideoCodec::HEVC : VideoCodec::H264;
        c.reason = "auto";
        return c;
    }
    const VideoCodec want = pref == CodecPreference::HEVC ? VideoCodec::HEVC : pref == CodecPreference::AV1 ? VideoCodec::AV1 : VideoCodec::H264;
    if (mutual & CodecMaskBit(want)) {
        c.codec = want;
        c.reason = "client override";
        return c;
    }
    c.codec = VideoCodec::H264;
    c.overrideFellBack = true;
    const bool hostHas = (hostEncodeMask & CodecMaskBit(want)) != 0;
    c.reason = std::string("client asked for ") + std::string(CodecDisplayName(want)) + " but " +
               (hostHas ? "the Client has no hardware decoder for it" : "this Host GPU cannot encode it") + "; using H.264";
    return c;
}

// "H.264 (NVENC -> DXVA)" / "HEVC (NVENC -> DXVA)" / "H.264 (NVENC -> software)".
[[nodiscard]] inline std::string CodecPathLabel(VideoCodec c, bool softwareDecode) {
    return std::string(CodecDisplayName(c)) + (softwareDecode ? " (NVENC -> software)" : " (NVENC -> DXVA)");
}

[[nodiscard]] inline std::string CodecMaskText(std::uint8_t mask) {
    std::string s;
    for (VideoCodec c : {VideoCodec::H264, VideoCodec::HEVC, VideoCodec::AV1}) {
        if (!(mask & CodecMaskBit(c))) continue;
        if (!s.empty()) s += "/";
        s += CodecDisplayName(c);
    }
    return s.empty() ? std::string("none") : s;
}

}  // namespace orbit
