#pragma once

// Remote-input authorisation policy. Every InputEvent that arrives from a
// client is passed through Decide() before anything can call SendInput().
//
// Rules (see docs/SECURITY.md):
//  * disabled by default; only the local user can enable it, per session;
//  * Host-controlled remote input lock (R4.3.2) blocks all remote input immediately,
//    releases only held remote keys/buttons, survives temporary disconnects/reconnects,
//    and can never be overridden by the Client;
//  * optional local input priority suspends or locks remote input on genuine local physical activity;
//  * a disconnect or the local emergency stop revokes session delivery immediately;
//  * focus loss suspends input and releases every held key/button;
//  * OS-escape shortcuts (Win, Alt+Tab, Alt+F4, Ctrl+Esc, ...) and privileged Host emergency
//    shortcuts (Ctrl+Alt+F12/F11, Ctrl+Shift+F12) are rejected;
//  * events are rate limited and malformed ones are rejected.

#include <algorithm>
#include <cstdint>
#include <set>
#include <utility>
#include <vector>

#include "network/Protocol.h"

namespace orbit::input {

enum class Decision : std::uint8_t {
    Accept,
    RejectDisabled,          // the host has not authorised input for this session
    RejectEmergencyStop,     // emergency stop latched; needs local re-enable
    RejectHostLocked,        // R4.3.2: Host owner locked remote input (video/audio stay active)
    RejectLocalPriority,     // R4.3.2: temporarily suspended due to local physical input activity
    RejectRateLimited,
    RejectInvalid,
    RejectFocusLost,         // target game window lost foreground or desktop locked
    RejectForbiddenShortcut, // OS-level or privileged Host shortcut blocked
};

enum class LocalInputPriorityMode : std::uint8_t {
    ManualLockOnly = 0,             // Default: only manual lock / emergency shortcut blocks remote input
    TemporarySuspendOnLocal = 1,    // Genuine local input suspends remote input for holdDurationUs
    RequireManualUnlockOnLocal = 2, // Genuine local input latches hostLocked_ until Host unlocks manually
};

enum class EmergencyLockShortcut : std::uint8_t {
    CtrlAltF12 = 0,
    CtrlAltF11 = 1,
    CtrlShiftF12 = 2,
};

class InputPolicy {
public:
    static constexpr std::uint32_t kMaxEventsPerSecond = 1000;
    static constexpr std::int64_t kDefaultLocalHoldUs = 2'500'000;
    static constexpr std::int64_t kDefaultMouseHoldUs = 3'000'000;

    // Only callable from local UI code paths (console key / host window).
    // Note: intentionally preserves `hostLocked_` across reconnects until explicitly unlocked by Host.
    void EnableByLocalUser() noexcept {
        enabled_ = true;
        emergencyStopped_ = false;
        focusSuspended_ = false;
    }

    // Local emergency stop: revokes input until the local user re-enables it.
    [[nodiscard]] std::vector<net::InputEventMsg> EmergencyStop() {
        emergencyStopped_ = true;
        return Revoke();
    }

    // Host-controlled temporary remote input lock (R4.3.2):
    // Keeps the authenticated session, video and audio alive, releases only held remote inputs,
    // persists across reconnects, and cannot be overridden by the Client.
    [[nodiscard]] std::vector<net::InputEventMsg> SetHostLocked(bool locked) {
        if (hostLocked_ != locked) ++generation_;
        hostLocked_ = locked;
        if (locked) {
            localSuspendUntilUs_ = 0;
            eventsInWindow_ = 0;
            return ReleaseHeld();
        }
        localSuspendUntilUs_ = 0;
        return {};
    }

    void SetLocalPriorityMode(LocalInputPriorityMode mode, std::int64_t holdDurationUs = kDefaultLocalHoldUs) noexcept {
        priorityMode_ = mode;
        localHoldDurationUs_ = std::max<std::int64_t>(holdDurationUs, 250'000);
        if (mode == LocalInputPriorityMode::ManualLockOnly) localSuspendUntilUs_ = 0;
    }

    [[nodiscard]] LocalInputPriorityMode PriorityMode() const noexcept { return priorityMode_; }

    // Called when genuine physical local keyboard/mouse activity is observed on the Host.
    // Manual lock always overrides automatic modes.
    [[nodiscard]] std::vector<net::InputEventMsg> OnLocalPhysicalActivity(std::int64_t nowUs) {
        if (!Enabled() || priorityMode_ == LocalInputPriorityMode::ManualLockOnly) return {};
        if (!IsSuspendedByLocalActivity(nowUs)) ++generation_;
        if (priorityMode_ == LocalInputPriorityMode::RequireManualUnlockOnLocal) {
            hostLocked_ = true;
            localSuspendUntilUs_ = 0;
            return ReleaseHeld();
        }
        localSuspendUntilUs_ = nowUs + localHoldDurationUs_;
        return ReleaseHeld();
    }

    // R9.1 automatic local mouse priority: pauses remote mouse and keyboard only. Independent of the host lock, which always wins
    // and never ends with the cooldown.
    void SetLocalMousePriority(bool on, std::int64_t holdUs = kDefaultMouseHoldUs) noexcept {
        mousePriority_ = on;
        mouseHoldUs_ = std::max<std::int64_t>(holdUs, 1);
        if (!on) mouseUntilUs_ = 0;
    }
    [[nodiscard]] std::vector<net::InputEventMsg> OnLocalMouse(std::int64_t nowUs) {
        if (!mousePriority_) return {};
        const bool already = nowUs < mouseUntilUs_;
        mouseUntilUs_ = nowUs + mouseHoldUs_;
        if (already) return {};
        ++generation_;
        return ReleaseHeld();
    }
    [[nodiscard]] bool IsPausedByLocalMouse(std::int64_t nowUs) const noexcept { return !hostLocked_ && nowUs < mouseUntilUs_; }
    [[nodiscard]] std::int64_t LocalMousePauseEndUs() const noexcept { return mouseUntilUs_; }

    // Session ended / disconnected: release held keys and clear session enable flag,
    // while preserving `hostLocked_` across reconnections.
    [[nodiscard]] std::vector<net::InputEventMsg> OnDisconnect() { return Revoke(); }

    // Target game window lost focus or session locked: suspend delivery and release held state.
    [[nodiscard]] std::vector<net::InputEventMsg> SuspendFocusLoss() {
        focusSuspended_ = true;
        return ReleaseHeld();
    }

    void ResumeFocus() noexcept { focusSuspended_ = false; }

    [[nodiscard]] Decision Decide(const net::InputEventMsg& e, std::int64_t nowUs) {
        if (emergencyStopped_) return Decision::RejectEmergencyStop;
        if (hostLocked_) return Decision::RejectHostLocked;
        if (!enabled_) return Decision::RejectDisabled;
        if (IsSuspendedByLocalActivity(nowUs) || IsPausedByLocalMouse(nowUs)) return Decision::RejectLocalPriority;
        if (focusSuspended_) return Decision::RejectFocusLost;
        if (e.generation != generation_) return Decision::RejectHostLocked;
        if (!Valid(e)) return Decision::RejectInvalid;
        if (IsForbiddenShortcut(e)) return Decision::RejectForbiddenShortcut;
        if (nowUs - windowStartUs_ >= 1'000'000) {
            windowStartUs_ = nowUs;
            eventsInWindow_ = 0;
        }
        if (eventsInWindow_ >= kMaxEventsPerSecond) {
            const bool heldRelease = !e.pressed &&
                ((e.kind == kMouseButton && pressedButtons_.contains(e.code)) ||
                 ((e.kind == kKey || e.kind == kKeyScan) && pressedKeys_.contains(HeldId(e.kind, e.code))));
            if (!heldRelease) return Decision::RejectRateLimited;
        } else {
            ++eventsInWindow_;
        }
        Track(e);
        return Decision::Accept;
    }

    [[nodiscard]] bool Enabled() const noexcept { return enabled_ && !emergencyStopped_ && !hostLocked_; }
    [[nodiscard]] bool SessionAuthorized() const noexcept { return enabled_ && !emergencyStopped_; }
    [[nodiscard]] std::uint64_t Generation() const noexcept { return generation_; }
    [[nodiscard]] bool HostLocked() const noexcept { return hostLocked_; }
    [[nodiscard]] bool IsSuspendedByLocalActivity(std::int64_t nowUs) const noexcept {
        return !hostLocked_ && priorityMode_ == LocalInputPriorityMode::TemporarySuspendOnLocal &&
               localSuspendUntilUs_ > 0 && nowUs < localSuspendUntilUs_;
    }
    [[nodiscard]] bool EmergencyLatched() const noexcept { return emergencyStopped_; }
    [[nodiscard]] bool FocusSuspended() const noexcept { return focusSuspended_; }
    [[nodiscard]] std::size_t PressedCount() const noexcept { return pressedKeys_.size() + pressedButtons_.size(); }

private:
    enum Kind : std::uint8_t { kKey = 1, kMouseMove = 2, kMouseButton = 3, kWheel = 4, kKeyScan = 5 };
    static constexpr std::uint32_t kExt = 0x100;
    static constexpr std::uint32_t HeldId(std::uint8_t kind, std::uint32_t code) noexcept {
        return (static_cast<std::uint32_t>(kind) << 16) | code;
    }

    static bool Valid(const net::InputEventMsg& e) {
        if (e.pressed > 1) return false;
        switch (e.kind) {
            case kKey: return e.code > 0 && e.code < 256;
            case kKeyScan: return (e.code & 0xFF) != 0 && e.code <= (kExt | 0xFF);
            case kMouseMove: return e.x >= -4096 && e.x <= 4096 && e.y >= -4096 && e.y <= 4096;
            case kMouseButton: return e.code >= 1 && e.code <= 5;
            case kWheel: return e.y >= -1200 && e.y <= 1200;
            default: return false;
        }
    }

    bool KeyHeld(std::uint32_t a, std::uint32_t b = 0, std::uint32_t c = 0) const noexcept {
        auto vk = [&](std::uint32_t v) { return v && pressedKeys_.contains(HeldId(kKey, v)); };
        return vk(a) || vk(b) || vk(c);
    }
    bool ScanHeld(std::uint32_t a, std::uint32_t b = 0) const noexcept {
        return pressedKeys_.contains(HeldId(kKeyScan, a)) || (b && pressedKeys_.contains(HeldId(kKeyScan, b)));
    }

    bool IsForbiddenShortcut(const net::InputEventMsg& e) const noexcept {
        if (!e.pressed) return false;
        if (e.kind == kKeyScan) return IsForbiddenScan(e.code);
        if (e.kind != kKey) return false;
        constexpr std::uint32_t kTab = 0x09, kShift = 0x10, kCtrl = 0x11, kAlt = 0x12, kEsc = 0x1B, kSpace = 0x20,
                                kDel = 0x2E, kLWin = 0x5B, kRWin = 0x5C, kApps = 0x5D, kSleep = 0x5F, kF4 = 0x73,
                                kF11 = 0x7A, kF12 = 0x7B,
                                kLShift = 0xA0, kRShift = 0xA1, kLCtrl = 0xA2, kRCtrl = 0xA3, kLAlt = 0xA4, kRAlt = 0xA5;

        if (e.code == kLWin || e.code == kRWin || e.code == kApps || e.code == kSleep) return true;
        const bool alt = KeyHeld(kAlt, kLAlt, kRAlt) || ScanHeld(kScAlt, kScAlt | kExt);
        const bool ctrl = KeyHeld(kCtrl, kLCtrl, kRCtrl) || ScanHeld(kScCtrl, kScCtrl | kExt);
        const bool shift = KeyHeld(kShift, kLShift, kRShift) || ScanHeld(kScLShift, kScRShift);
        if (alt && (e.code == kTab || e.code == kEsc || e.code == kF4 || e.code == kSpace)) return true;
        if (ctrl && e.code == kEsc) return true;
        if (ctrl && shift && e.code == kEsc) return true;
        if (ctrl && alt && e.code == kDel) return true;
        // Block remote input from triggering privileged Host emergency lock shortcuts.
        if (ctrl && alt && (e.code == kF12 || e.code == kF11)) return true;
        if (ctrl && shift && e.code == kF12) return true;
        return false;
    }

    static constexpr std::uint32_t kScEsc = 0x01, kScTab = 0x0F, kScCtrl = 0x1D, kScLShift = 0x2A, kScRShift = 0x36,
                                   kScAlt = 0x38, kScSpace = 0x39, kScF4 = 0x3E, kScF11 = 0x57, kScF12 = 0x58,
                                   kScDel = 0x53 | kExt, kScLWin = 0x5B | kExt, kScRWin = 0x5C | kExt,
                                   kScApps = 0x5D | kExt, kScSleep = 0x5F | kExt;

    bool IsForbiddenScan(std::uint32_t sc) const noexcept {
        if (sc == kScLWin || sc == kScRWin || sc == kScApps || sc == kScSleep) return true;
        const bool alt = KeyHeld(0x12, 0xA4, 0xA5) || ScanHeld(kScAlt, kScAlt | kExt);
        const bool ctrl = KeyHeld(0x11, 0xA2, 0xA3) || ScanHeld(kScCtrl, kScCtrl | kExt);
        const bool shift = KeyHeld(0x10, 0xA0, 0xA1) || ScanHeld(kScLShift, kScRShift);
        if (alt && (sc == kScTab || sc == kScEsc || sc == kScF4 || sc == kScSpace)) return true;
        if (ctrl && sc == kScEsc) return true;
        if (ctrl && alt && (sc == kScDel || sc == 0x53)) return true;
        // Block remote scan codes from triggering privileged Host emergency lock shortcuts.
        const std::uint32_t baseSc = sc & 0xFFu;
        if (ctrl && alt && (baseSc == kScF12 || baseSc == kScF11)) return true;
        if (ctrl && shift && baseSc == kScF12) return true;
        return false;
    }

    void Track(const net::InputEventMsg& e) {
        if (e.kind == kKey || e.kind == kKeyScan) {
            if (e.pressed) pressedKeys_.insert(HeldId(e.kind, e.code));
            else pressedKeys_.erase(HeldId(e.kind, e.code));
        } else if (e.kind == kMouseButton) {
            if (e.pressed) pressedButtons_.insert(e.code);
            else pressedButtons_.erase(e.code);
        }
    }

    std::vector<net::InputEventMsg> ReleaseHeld() {
        std::vector<net::InputEventMsg> releases;
        for (auto k : pressedKeys_) {
            releases.push_back({static_cast<std::uint8_t>(k >> 16), k & 0xFFFFu, 0, 0, 0});
        }
        for (auto b : pressedButtons_) releases.push_back({kMouseButton, b, 0, 0, 0});
        pressedKeys_.clear();
        pressedButtons_.clear();
        return releases;
    }

    std::vector<net::InputEventMsg> Revoke() {
        enabled_ = false;
        return ReleaseHeld();
    }

    bool enabled_ = false;  // disabled by default
    bool emergencyStopped_ = false;
    bool hostLocked_ = false;
    std::uint64_t generation_ = 0;
    bool focusSuspended_ = false;
    LocalInputPriorityMode priorityMode_ = LocalInputPriorityMode::ManualLockOnly;
    std::int64_t localHoldDurationUs_ = kDefaultLocalHoldUs;
    std::int64_t localSuspendUntilUs_ = 0;
    bool mousePriority_ = false;  // R9.1
    std::int64_t mouseHoldUs_ = kDefaultMouseHoldUs, mouseUntilUs_ = 0;
    std::set<std::uint32_t> pressedKeys_, pressedButtons_;
    std::int64_t windowStartUs_ = 0;
    std::uint32_t eventsInWindow_ = 0;
};

}  // namespace orbit::input
