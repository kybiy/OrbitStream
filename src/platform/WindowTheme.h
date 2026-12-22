#pragma once

// R4.3.2 Native Win32 window chrome theming (DWM dark/light mode + Win11 caption/text/border colors)
// and pure borderless-fullscreen window style transition calculations.
//
// Preserves standard caption buttons (minimize, maximize/restore, close), Windows 11 Snap Layouts,
// active/inactive window frame states, and MSAA accessibility without custom WM_NCCALCSIZE hacks.

#include <windows.h>

#include <cstdint>

namespace orbit::platform {

struct WindowFrameStyles {
    LONG_PTR style = 0;
    LONG_PTR exStyle = 0;

    [[nodiscard]] constexpr bool operator==(const WindowFrameStyles&) const noexcept = default;
};

// Pure calculation: strips overlapped caption, thickframe, dialog frame, maximize/minimize flags
// and 3D window edges, producing a clean WS_POPUP style that covers 100% of a monitor's rcMonitor
// with clientRect == outerWindowRect (zero 1px/7px DWM border and zero title bar).
[[nodiscard]] constexpr WindowFrameStyles ComputeBorderlessFullscreenStyles(WindowFrameStyles windowed) noexcept {
    constexpr LONG_PTR kStripStyle =
        WS_OVERLAPPEDWINDOW | WS_POPUPWINDOW | WS_CAPTION | WS_THICKFRAME | WS_MINIMIZE | WS_MAXIMIZE | WS_DLGFRAME | WS_BORDER | WS_SYSMENU;
    constexpr LONG_PTR kStripExStyle =
        WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE | WS_EX_OVERLAPPEDWINDOW;
    WindowFrameStyles fs;
    fs.style = (windowed.style & ~kStripStyle) | WS_POPUP;
    fs.exStyle = windowed.exStyle & ~kStripExStyle;
    return fs;
}

[[nodiscard]] constexpr bool IsCleanBorderlessPopupStyle(WindowFrameStyles s) noexcept {
    constexpr LONG_PTR kForbiddenStyle = WS_CAPTION | WS_THICKFRAME | WS_DLGFRAME | WS_BORDER | WS_MAXIMIZE;
    constexpr LONG_PTR kForbiddenEx = WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE;
    return (s.style & WS_POPUP) != 0 && (s.style & kForbiddenStyle) == 0 && (s.exStyle & kForbiddenEx) == 0;
}

struct NativeWindowThemeSpec {
    bool dark = true;
    COLORREF captionColor = RGB(15, 20, 32);  // #0F1420 (matches OrbitStream dark surface)
    COLORREF textColor = RGB(236, 242, 252);
    COLORREF borderColor = RGB(36, 46, 66);
};

[[nodiscard]] NativeWindowThemeSpec MakeNativeWindowThemeSpec(bool darkTheme) noexcept;

struct NativeWindowThemeResult {
    bool darkAttributeApplied = false;
    bool captionColorApplied = false;
    bool textColorApplied = false;
    bool borderColorApplied = false;
    NativeWindowThemeSpec spec{};
};

// Applies DWM immersive dark/light mode (Win10 1809+ / Win11) and exact caption/text/border colors
// on Windows 11 (build 22000+) with graceful fallback when attributes are unsupported.
NativeWindowThemeResult ApplyNativeWindowTheme(HWND hwnd, bool darkTheme) noexcept;

}  // namespace orbit::platform
