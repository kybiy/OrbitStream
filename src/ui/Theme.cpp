#include "ui/Theme.h"

namespace orbit::ui {

namespace {
struct AccentSet {
    Color base, hover, pressed;
};
AccentSet AccentColors(Accent a, ThemeMode mode) noexcept {
    const bool dark = mode == ThemeMode::Dark;
    switch (a) {
        case Accent::Teal:
            return dark ? AccentSet{Hex(0x2BC4A8), Hex(0x45D3B9), Hex(0x22A38C)}
                        : AccentSet{Hex(0x0F8C77), Hex(0x13A08A), Hex(0x0B7363)};
        case Accent::Violet:
            return dark ? AccentSet{Hex(0x8B7CF6), Hex(0x9E92F8), Hex(0x7465E0)}
                        : AccentSet{Hex(0x6A55E8), Hex(0x7C69F0), Hex(0x5744CC)};
        case Accent::Amber:
            return dark ? AccentSet{Hex(0xE8A33D), Hex(0xF0B357), Hex(0xCC8B2B)}
                        : AccentSet{Hex(0xB86E0A), Hex(0xCC7D12), Hex(0x9C5C06)};
        case Accent::Blue:
        default:
            return dark ? AccentSet{Hex(0x4C8DFF), Hex(0x6A9FFF), Hex(0x3A76E0)}
                        : AccentSet{Hex(0x2563EB), Hex(0x3B73F0), Hex(0x1D4FC4)};
    }
}
}  // namespace

Palette MakePalette(ThemeMode mode, Accent accent) noexcept {
    const AccentSet ac = AccentColors(accent, mode);
    Palette p;
    p.mode = mode;
    p.accent = ac.base;
    p.accentHover = ac.hover;
    p.accentPressed = ac.pressed;
    if (mode == ThemeMode::Dark) {
        p.bg = Hex(0x0C1018);
        p.bgGradientTop = Hex(0x121A2A);
        p.sidebar = Hex(0x0A0E15);
        p.surface = Hex(0x151B27);
        p.surfaceRaised = Hex(0x1B2231);
        p.surfaceHover = Hex(0x1E2636);
        p.surfacePressed = Hex(0x242D40);
        p.field = Hex(0x0F141E);
        p.border = Hex(0xFFFFFF, 0.07f);
        p.borderStrong = Hex(0xFFFFFF, 0.14f);
        p.text = Hex(0xE9EDF5);
        p.textMuted = Hex(0xA3ADBF);
        p.textFaint = Hex(0x6E788B);
        p.accentSoft = ac.base.WithAlpha(0.16f);
        p.onAccent = Hex(0x07101F);
        p.success = Hex(0x3CCB7F);
        p.warning = Hex(0xF0B44C);
        p.danger = Hex(0xF06A6A);
        p.info = Hex(0x5FA8F5);
        p.scrim = Hex(0x03060B, 0.66f);
        p.focusRing = ac.hover.WithAlpha(0.95f);
        p.videoBg = Hex(0x000000);
    } else {
        p.bg = Hex(0xF3F5F9);
        p.bgGradientTop = Hex(0xE8EEF8);
        p.sidebar = Hex(0xE9EDF4);
        p.surface = Hex(0xFFFFFF);
        p.surfaceRaised = Hex(0xFFFFFF);
        p.surfaceHover = Hex(0xEEF2F8);
        p.surfacePressed = Hex(0xE2E8F2);
        p.field = Hex(0xFFFFFF);
        p.border = Hex(0x0B1220, 0.10f);
        p.borderStrong = Hex(0x0B1220, 0.20f);
        p.text = Hex(0x111827);
        p.textMuted = Hex(0x4B5563);
        p.textFaint = Hex(0x7A8494);
        p.accentSoft = ac.base.WithAlpha(0.12f);
        p.onAccent = Hex(0xFFFFFF);
        p.success = Hex(0x178A4F);
        p.warning = Hex(0xA9650B);
        p.danger = Hex(0xC23B3B);
        p.info = Hex(0x2563EB);
        p.scrim = Hex(0x0B1220, 0.40f);
        p.focusRing = ac.base;
        p.videoBg = Hex(0x000000);
    }
    return p;
}

}  // namespace orbit::ui
