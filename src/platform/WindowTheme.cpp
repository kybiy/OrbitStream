#include "platform/WindowTheme.h"

#include <dwmapi.h>

namespace orbit::platform {
namespace {

// Documented DWMWA_* constants (defined explicitly so builds succeed regardless of SDK header version).
constexpr DWORD kDwmwaUseImmersiveDarkModeLegacy = 19;  // Win10 1809..1909
constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;        // Win10 2004+ & Win11
constexpr DWORD kDwmwaBorderColor = 34;                 // Win11 22000+
constexpr DWORD kDwmwaCaptionColor = 35;                // Win11 22000+
constexpr DWORD kDwmwaTextColor = 36;                   // Win11 22000+

}  // namespace

NativeWindowThemeSpec MakeNativeWindowThemeSpec(bool darkTheme) noexcept {
    NativeWindowThemeSpec s;
    s.dark = darkTheme;
    if (darkTheme) {
        s.captionColor = RGB(15, 20, 32);    // #0F1420 dark surface
        s.textColor = RGB(236, 242, 252);    // #ECF2FC crisp light title
        s.borderColor = RGB(36, 46, 66);     // #242E42 subtle frame border
    } else {
        s.captionColor = RGB(244, 246, 250); // #F4F6FA light surface
        s.textColor = RGB(18, 24, 38);       // #121826 dark title
        s.borderColor = RGB(212, 219, 230);  // #D4DBE6 light frame border
    }
    return s;
}

NativeWindowThemeResult ApplyNativeWindowTheme(HWND hwnd, bool darkTheme) noexcept {
    NativeWindowThemeResult out;
    out.spec = MakeNativeWindowThemeSpec(darkTheme);
    if (!hwnd || !::IsWindow(hwnd)) return out;

    const BOOL darkFlag = darkTheme ? TRUE : FALSE;
    HRESULT hr = ::DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &darkFlag, sizeof(darkFlag));
    if (FAILED(hr)) {
        hr = ::DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkModeLegacy, &darkFlag, sizeof(darkFlag));
    }
    out.darkAttributeApplied = SUCCEEDED(hr);

    // Windows 11 exact caption, text, and border colors (gracefully ignored on Windows 10).
    out.captionColorApplied =
        SUCCEEDED(::DwmSetWindowAttribute(hwnd, kDwmwaCaptionColor, &out.spec.captionColor, sizeof(COLORREF)));
    out.textColorApplied =
        SUCCEEDED(::DwmSetWindowAttribute(hwnd, kDwmwaTextColor, &out.spec.textColor, sizeof(COLORREF)));
    out.borderColorApplied =
        SUCCEEDED(::DwmSetWindowAttribute(hwnd, kDwmwaBorderColor, &out.spec.borderColor, sizeof(COLORREF)));
    return out;
}

}  // namespace orbit::platform
