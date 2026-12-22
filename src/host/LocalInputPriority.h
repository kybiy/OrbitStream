#pragma once

// R9.1 automatic local mouse priority. The Host window already receives Raw Input (RIDEV_INPUTSINK on WM_INPUT: no global hook,
// nothing added to the game's input path). This class decides which of those packets mean "the person at the Host is using the
// mouse". It is pure: tests feed it samples and never touch the real mouse.
//
// SendInput packets (OrbitStream's own injection, remote-access tools) carry no device handle and never count. Precision
// touchpads are reported by Windows the same way, so on a laptop only an external mouse is noticed.

#include <windows.h>

#include <cstdint>

namespace orbit::host {

struct RawMouseSample {
    HANDLE device = nullptr;    // RAWINPUTHEADER::hDevice
    ULONG_PTR extraInfo = 0;    // RAWMOUSE::ulExtraInformation
    USHORT flags = 0;           // RAWMOUSE::usFlags (MOUSE_MOVE_ABSOLUTE ...)
    USHORT buttonFlags = 0;     // RAWMOUSE::usButtonFlags: buttons and wheels
    LONG x = 0, y = 0;
};

class LocalMouseDetector {
public:
    static constexpr std::int64_t kWindowUs = 250'000;
    static constexpr std::int64_t kDeadzone = 14;  // net displacement inside the window, in mouse counts (~ pixels)

    // True when the sample is deliberate physical use: any button or wheel at once, movement past the deadzone.
    [[nodiscard]] bool OnSample(const RawMouseSample& s, std::int64_t nowUs) noexcept;

private:
    std::int64_t windowStartUs_ = 0, sumX_ = 0, sumY_ = 0;
    HANDLE absoluteDevice_ = nullptr;  // last tablet / virtual machine mouse and its position
    LONG absoluteX_ = 0, absoluteY_ = 0;
};

}  // namespace orbit::host
