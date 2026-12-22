#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <string>
#include <string_view>

namespace orbit {

struct Rect {
    std::int32_t left = 0;
    std::int32_t top = 0;
    std::int32_t right = 0;
    std::int32_t bottom = 0;

    [[nodiscard]] constexpr std::int32_t Width() const noexcept { return right - left; }
    [[nodiscard]] constexpr std::int32_t Height() const noexcept { return bottom - top; }
    [[nodiscard]] constexpr bool operator==(const Rect&) const noexcept = default;
};

enum class PresentationMode : std::uint8_t {
    NativeFit = 0,   // Preserve original aspect ratio (default; no black bars when source matches display)
    FillScreen = 1,  // Proportionally crop excess source area to fill the display without distortion
    Stretch = 2,     // Fill the entire display with distortion only when explicitly selected
};

[[nodiscard]] inline std::string_view ToString(PresentationMode m) noexcept {
    switch (m) {
        case PresentationMode::NativeFit: return "native-fit";
        case PresentationMode::FillScreen: return "fill-screen";
        case PresentationMode::Stretch: return "stretch";
    }
    return "native-fit";
}

struct PresentationRects {
    Rect src;
    Rect dst;
    bool hasLetterbox = false;
    bool hasCrop = false;
    bool isStretched = false;
};

// Largest rectangle with the source aspect ratio that fits (centred) inside
// the destination — i.e. letterbox / pillarbox. Coordinates are even so the
// result can be used directly for 4:2:0 surfaces.
[[nodiscard]] constexpr Rect FitPreservingAspect(std::uint32_t srcW, std::uint32_t srcH,
                                                 std::uint32_t dstW, std::uint32_t dstH) noexcept {
    if (srcW == 0 || srcH == 0 || dstW == 0 || dstH == 0) return {};
    std::uint64_t w = dstW;
    std::uint64_t h = static_cast<std::uint64_t>(dstW) * srcH / srcW;
    if (h > dstH) {
        h = dstH;
        w = static_cast<std::uint64_t>(dstH) * srcW / srcH;
    }
    w &= ~1ull;
    h &= ~1ull;
    if (w == 0) w = (dstW >= 2) ? 2 : dstW;
    if (h == 0) h = (dstH >= 2) ? 2 : dstH;
    const auto left = static_cast<std::int32_t>(((dstW - w) / 2) & ~1u);
    const auto top = static_cast<std::int32_t>(((dstH - h) / 2) & ~1u);
    return Rect{left, top, left + static_cast<std::int32_t>(w), top + static_cast<std::int32_t>(h)};
}

[[nodiscard]] inline bool AreAspectsCompatible(std::uint32_t w1, std::uint32_t h1,
                                               std::uint32_t w2, std::uint32_t h2,
                                               double tolerance = 0.025) noexcept {
    if (w1 == 0 || h1 == 0 || w2 == 0 || h2 == 0) return false;
    const double a1 = static_cast<double>(w1) / static_cast<double>(h1);
    const double a2 = static_cast<double>(w2) / static_cast<double>(h2);
    return std::abs(a1 - a2) / std::max(a1, a2) <= tolerance;
}

// Computes exact source and destination rectangles for the chosen presentation mode.
[[nodiscard]] inline PresentationRects ComputePresentationRects(std::uint32_t srcW, std::uint32_t srcH,
                                                                std::uint32_t dstW, std::uint32_t dstH,
                                                                PresentationMode mode) noexcept {
    PresentationRects out{};
    if (srcW == 0 || srcH == 0 || dstW == 0 || dstH == 0) return out;
    const Rect fullSrc{0, 0, static_cast<std::int32_t>(srcW), static_cast<std::int32_t>(srcH)};
    const Rect fullDst{0, 0, static_cast<std::int32_t>(dstW), static_cast<std::int32_t>(dstH)};

    if (mode == PresentationMode::Stretch) {
        out.src = fullSrc;
        out.dst = fullDst;
        out.isStretched = !AreAspectsCompatible(srcW, srcH, dstW, dstH, 0.005);
        return out;
    }

    if (mode == PresentationMode::FillScreen) {
        out.dst = fullDst;
        const std::uint64_t lhs = static_cast<std::uint64_t>(srcW) * dstH;
        const std::uint64_t rhs = static_cast<std::uint64_t>(dstW) * srcH;
        if (lhs == rhs) {
            out.src = fullSrc;
            return out;
        }
        std::uint32_t cropW = srcW;
        std::uint32_t cropH = srcH;
        if (lhs > rhs) {
            // Source is wider than display: crop left/right symmetrically.
            cropW = std::max<std::uint32_t>(
                1, static_cast<std::uint32_t>((static_cast<std::uint64_t>(srcH) * dstW + dstH / 2) / dstH));
            cropW = std::min(cropW, srcW);
        } else {
            // Source is taller than display: crop top/bottom symmetrically.
            cropH = std::max<std::uint32_t>(
                1, static_cast<std::uint32_t>((static_cast<std::uint64_t>(srcW) * dstH + dstW / 2) / dstW));
            cropH = std::min(cropH, srcH);
        }
        const auto sx = static_cast<std::int32_t>((srcW - cropW) / 2);
        const auto sy = static_cast<std::int32_t>((srcH - cropH) / 2);
        out.src = Rect{sx, sy, sx + static_cast<std::int32_t>(cropW), sy + static_cast<std::int32_t>(cropH)};
        out.hasCrop = (cropW < srcW || cropH < srcH);
        return out;
    }

    // NativeFit: preserve aspect ratio.
    out.src = fullSrc;
    out.dst = FitPreservingAspect(srcW, srcH, dstW, dstH);
    out.hasLetterbox = (out.dst.left > 0 || out.dst.top > 0 ||
                        out.dst.right < fullDst.right || out.dst.bottom < fullDst.bottom);
    return out;
}

// R4.3.2: Unwraps any Host-side FitPreservingAspect padding when capture (sourceW x sourceH) had a
// different aspect ratio than the encoded frame (frameW x frameH), preventing 4-sided "postage stamp"
// bars and allowing FillScreen / Stretch on the Client to act on the real active game rectangle.
[[nodiscard]] inline PresentationRects ComputeUnwrappedPresentationRects(std::uint32_t sourceW, std::uint32_t sourceH,
                                                                         std::uint32_t frameW, std::uint32_t frameH,
                                                                         std::uint32_t dstW, std::uint32_t dstH,
                                                                         PresentationMode mode) noexcept {
    if (sourceW == 0 || sourceH == 0 || frameW == 0 || frameH == 0 ||
        AreAspectsCompatible(sourceW, sourceH, frameW, frameH, 0.005)) {
        return ComputePresentationRects(frameW, frameH, dstW, dstH, mode);
    }
    const Rect active = FitPreservingAspect(sourceW, sourceH, frameW, frameH);
    const auto aw = static_cast<std::uint32_t>(std::max<std::int32_t>(active.Width(), 1));
    const auto ah = static_cast<std::uint32_t>(std::max<std::int32_t>(active.Height(), 1));
    auto rects = ComputePresentationRects(aw, ah, dstW, dstH, mode);
    rects.src.left += active.left;
    rects.src.top += active.top;
    rects.src.right += active.left;
    rects.src.bottom += active.top;
    return rects;
}

[[nodiscard]] inline std::string AspectRatioLabel(std::uint32_t w, std::uint32_t h) {
    if (w == 0 || h == 0) return "unknown";
    const double ratio = static_cast<double>(w) / static_cast<double>(h);
    auto isNear = [&](double target) { return std::abs(ratio - target) <= 0.025; };
    if (isNear(16.0 / 9.0)) return "16:9";
    if (isNear(16.0 / 10.0)) return "16:10";
    if (isNear(4.0 / 3.0)) return "4:3";
    if (isNear(5.0 / 4.0)) return "5:4";
    if (std::abs(ratio - (21.0 / 9.0)) <= 0.06) return "21:9";
    if (std::abs(ratio - (32.0 / 9.0)) <= 0.06) return "32:9";
    const std::uint32_t g = std::gcd(w, h);
    return std::to_string(w / g) + ":" + std::to_string(h / g);
}

struct MonitorBounds {
    std::int32_t left = 0;
    std::int32_t top = 0;
    std::int32_t right = 0;
    std::int32_t bottom = 0;
    std::uint32_t dpi = 96;

    [[nodiscard]] constexpr std::int32_t Width() const noexcept { return right - left; }
    [[nodiscard]] constexpr std::int32_t Height() const noexcept { return bottom - top; }
};

// Returns exact physical pixel bounds covering the full monitor (including taskbar area).
[[nodiscard]] inline Rect ComputeBorderlessFullscreenBounds(const MonitorBounds& m) noexcept {
    if (m.right <= m.left || m.bottom <= m.top) return {};
    return Rect{m.left, m.top, m.right, m.bottom};
}

[[nodiscard]] inline std::uint32_t PhysicalPixelsFromDip(float dip, std::uint32_t dpi) noexcept {
    if (dip <= 0.0f) return 0;
    const std::uint32_t safeDpi = dpi == 0 ? 96u : dpi;
    return static_cast<std::uint32_t>(std::lround(dip * static_cast<double>(safeDpi) / 96.0));
}

[[nodiscard]] inline float DipFromPhysicalPixels(std::uint32_t px, std::uint32_t dpi) noexcept {
    const std::uint32_t safeDpi = dpi == 0 ? 96u : dpi;
    return static_cast<float>(static_cast<double>(px) * 96.0 / static_cast<double>(safeDpi));
}

// R4.3.2: Classifies why black borders (letterbox / pillarbox) appear in the Client viewport,
// distinguishing windowed title-bar/taskbar aspect reduction from genuine game/monitor aspect differences.
enum class LetterboxOrigin : std::uint8_t {
    None = 0,                         // Full viewport occupied without bars, crop or distortion
    WindowedChromeAspectMismatch = 1, // Client is windowed/maximized (title bar/taskbar reduce client-area aspect)
    HostAndClientAspectMismatch = 2,  // Streamed frame aspect differs from Client monitor aspect (e.g. 16:9 on 5:4 / 16:10)
    GameWindowAspectMismatch = 3,     // Captured game window aspect differs from encoded/display aspect
    CroppedFillScreen = 4,            // FillScreen active (proportional crop, no black bars)
    StretchedToFill = 5,              // Stretch active (distorted fill, no black bars)
};

[[nodiscard]] inline std::string_view ToString(LetterboxOrigin o) noexcept {
    switch (o) {
        case LetterboxOrigin::None: return "none";
        case LetterboxOrigin::WindowedChromeAspectMismatch: return "windowed-chrome-aspect-mismatch";
        case LetterboxOrigin::HostAndClientAspectMismatch: return "host-client-aspect-mismatch";
        case LetterboxOrigin::GameWindowAspectMismatch: return "game-window-aspect-mismatch";
        case LetterboxOrigin::CroppedFillScreen: return "cropped-fill-screen";
        case LetterboxOrigin::StretchedToFill: return "stretched-to-fill";
    }
    return "none";
}

struct ViewportDiagnosticInput {
    bool clientFullscreen = false;
    std::uint32_t clientMonitorW = 0, clientMonitorH = 0;
    std::uint32_t clientViewportW = 0, clientViewportH = 0;
    std::uint32_t captureW = 0, captureH = 0;
    std::uint32_t frameW = 0, frameH = 0;
    PresentationMode mode = PresentationMode::NativeFit;
};

[[nodiscard]] inline LetterboxOrigin ClassifyLetterboxOrigin(const ViewportDiagnosticInput& in) noexcept {
    if (in.frameW == 0 || in.frameH == 0 || in.clientViewportW == 0 || in.clientViewportH == 0) {
        return LetterboxOrigin::None;
    }
    const auto rects = ComputePresentationRects(in.frameW, in.frameH, in.clientViewportW, in.clientViewportH, in.mode);
    if (in.mode == PresentationMode::FillScreen && rects.hasCrop) return LetterboxOrigin::CroppedFillScreen;
    if (in.mode == PresentationMode::Stretch && rects.isStretched) return LetterboxOrigin::StretchedToFill;

    // Also check if the game window itself had a different aspect than the encoded frame (Host-baked bars).
    if (in.captureW > 0 && in.captureH > 0 && !AreAspectsCompatible(in.captureW, in.captureH, in.frameW, in.frameH, 0.015)) {
        return LetterboxOrigin::GameWindowAspectMismatch;
    }
    if (!rects.hasLetterbox) return LetterboxOrigin::None;

    // If the frame WOULD fit the Client monitor without bars in true fullscreen, then the bars are
    // caused by running windowed/maximized with a visible title bar / taskbar!
    if (!in.clientFullscreen && in.clientMonitorW > 0 && in.clientMonitorH > 0 &&
        AreAspectsCompatible(in.frameW, in.frameH, in.clientMonitorW, in.clientMonitorH, 0.015)) {
        return LetterboxOrigin::WindowedChromeAspectMismatch;
    }
    return LetterboxOrigin::HostAndClientAspectMismatch;
}

}  // namespace orbit
