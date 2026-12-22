#pragma once

// OrbitStream design tokens (R4). Every colour, spacing step, radius, type size and
// motion duration used by the Host and Client interfaces comes from here so both
// applications stay visually consistent. Values are in device-independent pixels.

#include <cstdint>

namespace orbit::ui {

struct Color {
    float r = 0, g = 0, b = 0, a = 1;
    [[nodiscard]] constexpr Color WithAlpha(float alpha) const noexcept { return {r, g, b, alpha}; }
    [[nodiscard]] constexpr Color Mix(const Color& o, float t) const noexcept {
        return {r + (o.r - r) * t, g + (o.g - g) * t, b + (o.b - b) * t, a + (o.a - a) * t};
    }
    [[nodiscard]] constexpr bool operator==(const Color&) const noexcept = default;
};

[[nodiscard]] constexpr Color Hex(std::uint32_t rgb, float a = 1.0f) noexcept {
    return {static_cast<float>((rgb >> 16) & 0xFF) / 255.0f, static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
            static_cast<float>(rgb & 0xFF) / 255.0f, a};
}

enum class ThemeMode : std::uint8_t { Dark = 0, Light = 1 };
// Host uses Blue, Client uses Teal by default; users may pick another accent.
enum class Accent : std::uint8_t { Blue = 0, Teal = 1, Violet = 2, Amber = 3 };

struct Palette {
    ThemeMode mode = ThemeMode::Dark;
    Color bg;             // window background (deep charcoal / navy)
    Color bgGradientTop;  // subtle top-of-window gradient
    Color sidebar;
    Color surface;        // cards, panels
    Color surfaceRaised;  // menus, dialogs, overlay panels
    Color surfaceHover;
    Color surfacePressed;
    Color field;          // text fields
    Color border;         // hairlines (low contrast by design)
    Color borderStrong;
    Color text;
    Color textMuted;
    Color textFaint;
    Color accent;
    Color accentHover;
    Color accentPressed;
    Color accentSoft;     // translucent accent fills (selection, badges)
    Color onAccent;       // text on accent
    Color success;
    Color warning;
    Color danger;
    Color info;
    Color scrim;          // modal backdrop
    Color focusRing;
    Color videoBg;
};

[[nodiscard]] Palette MakePalette(ThemeMode mode, Accent accent) noexcept;

namespace tokens {
// Spacing scale (4-pt grid).
inline constexpr float kSpace1 = 4, kSpace2 = 8, kSpace3 = 12, kSpace4 = 16, kSpace5 = 20, kSpace6 = 24, kSpace8 = 32,
                       kSpace10 = 40, kSpace12 = 48;
// Corner radii.
inline constexpr float kRadiusSm = 6, kRadiusMd = 10, kRadiusLg = 14, kRadiusXl = 20, kRadiusPill = 999;
// Type scale (DIPs). The smallest size used for body copy is 13 (no tiny fonts).
inline constexpr float kTextCaption = 12, kTextSmall = 13, kTextBody = 14, kTextSubtitle = 16, kTextTitle = 20,
                       kTextHeadline = 26, kTextDisplay = 34;
// Controls.
inline constexpr float kControlH = 36, kControlLargeH = 44, kControlSmallH = 30, kIconSize = 18, kStroke = 1.6f;
// Layout.
inline constexpr float kSidebarExpanded = 232, kSidebarCollapsed = 68, kSidebarAutoCollapseBelow = 900;
inline constexpr float kPagePadding = 32, kPagePaddingCompact = 16, kCompactBelow = 720, kMaxContentWidth = 1320;
// Game cards keep Steam header proportions (460x215) for consistent artwork.
inline constexpr float kCoverAspect = 460.0f / 215.0f, kCardMinWidth = 200, kCardIdealWidth = 248, kCardMaxWidth = 300;
// Motion (milliseconds). Reduced-motion turns every duration into 0.
inline constexpr float kMotionFast = 110, kMotionNormal = 180, kMotionSlow = 260;
// Caret blink and spinner cadence: the only periodic redraws a static screen may cause.
inline constexpr int kCaretBlinkMs = 530, kSpinnerFrameMs = 33;
}  // namespace tokens

}  // namespace orbit::ui
