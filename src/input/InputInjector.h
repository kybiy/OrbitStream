#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>

#include "input/InputPolicy.h"
#include "input/VirtualGamepad.h"
#include "network/Protocol.h"

namespace orbit::input {

// Tag stamped onto INPUT.ki.dwExtraInfo / INPUT.mi.dwExtraInfo for every SendInput() call
// emitted by OrbitStream ("ORBTINPT"), allowing injected-origin classification without global hooks.
inline constexpr ULONG_PTR kOrbitInjectedExtraInfo = static_cast<ULONG_PTR>(0x4F524254u);

// Pure origin classifier for Win32 RAWINPUT / low-level input metadata:
// - Returns false if `extraInfo == kOrbitInjectedExtraInfo` (tagged by OrbitStream).
// - Returns false if `rawInputDevice == nullptr` (Win32 SendInput synthetic packet without HID device handle).
// A device handle indicates device-backed input. Virtual HID drivers may look identical to hardware.
[[nodiscard]] constexpr bool IsGenuinePhysicalLocalInput(HANDLE rawInputDevice, ULONG_PTR extraInfo) noexcept {
    if (extraInfo == kOrbitInjectedExtraInfo) return false;
    if (rawInputDevice == nullptr) return false;
    return true;
}

// Per-session delivery counters (R4/R4.3.2 diagnostics). Never contains key codes or text.
struct InputCounters {
    std::uint32_t received = 0, accepted = 0, injected = 0, injectFailures = 0;
    std::uint32_t rejectedDisabled = 0, rejectedFocus = 0, rejectedShortcut = 0, rejectedRate = 0, rejectedInvalid = 0;
    std::uint32_t rejectedLocked = 0, rejectedLocalPriority = 0;
    std::uint32_t lastInjectError = 0;  // GetLastError() of the last failed SendInput (5 = access denied / UIPI)
};

class InputInjector {
public:
    using TargetValidator = std::function<bool(HWND targetWindow)>;
    using Sink = std::function<UINT(const INPUT& in)>;
    void SetSinkForTesting(Sink sink, bool assumeDesktop);

    [[nodiscard]] InputCounters Counters() const;
    void ResetCounters();
    [[nodiscard]] net::InputState CurrentState(bool gameRunning, bool targetElevatedAboveHost,
                                               std::int64_t nowUs = 0, std::uint64_t* activeGeneration = nullptr) const;

    void EnableByLocalUser();
    void DisableAndRelease();
    void EmergencyStop();

    // R4.3.2 Host-controlled remote input lock & local input priority.
    void SetHostLocked(bool locked);
    void ObserveLocalButton(UINT vk, bool down);
    [[nodiscard]] bool IsHostLocked() const;
    void SetLocalPriorityMode(LocalInputPriorityMode mode,
                              std::int64_t holdDurationUs = InputPolicy::kDefaultLocalHoldUs);
    [[nodiscard]] LocalInputPriorityMode PriorityMode() const;
    // Called when genuine local physical activity is detected; returns true if remote input was suspended/locked.
    bool NotifyLocalPhysicalActivity(std::int64_t nowUs);

    // R9.1: deliberate physical use of the Host mouse. True when a pause of the remote mouse and keyboard starts now.
    void SetLocalMousePriority(bool on, std::int64_t holdUs = InputPolicy::kDefaultMouseHoldUs);
    bool NotifyLocalMouse(std::int64_t nowUs);
    [[nodiscard]] bool IsPausedByLocalMouse(std::int64_t nowUs) const;
    [[nodiscard]] std::int64_t LocalMousePauseEndUs() const;

    void SetActiveTarget(HWND targetWindow, TargetValidator isTargetForegroundValid,
                         TargetValidator isAuthorizedWindow = {});
    void ClearActiveTarget();
    // Explicitly triggered local action to bring the authorized game window back to foreground.
    bool BringTargetToForeground() const;

    [[nodiscard]] Decision Deliver(const net::InputEventMsg& e, std::int64_t nowUs);
    [[nodiscard]] bool CheckFocusAndCleanup();
    // R6.0: the same gates as keyboard/mouse (authorisation, emergency stop, host lock, local priority, focus /
    // secure desktop) for virtual gamepad packets.
    [[nodiscard]] GamepadGate GamepadGateNow(std::int64_t nowUs) const;

    [[nodiscard]] bool Enabled() const;
    [[nodiscard]] bool SessionAuthorized() const;
    [[nodiscard]] std::size_t PressedCount() const;

private:
    void InjectEvent(const net::InputEventMsg& e);
    void InjectAll(const std::vector<net::InputEventMsg>& events);
    [[nodiscard]] bool IsDesktopAndTargetReadyLocked() const;

    mutable std::mutex mutex_;
    InputPolicy policy_;
    HWND targetWindow_ = nullptr;
    TargetValidator validator_, authorizedWindow_;
    Sink sink_;
    bool assumeDesktop_ = false;
    InputCounters counters_;
    std::set<UINT> localDown_, injectedDown_;
    std::map<UINT, net::InputEventMsg> pendingReleases_;
};

}  // namespace orbit::input
