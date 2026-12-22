#include "input/InputInjector.h"

#include "core/Clock.h"
#include "core/Log.h"

namespace orbit::input {
namespace {

bool IsInputDesktopWritable() {
    HDESK desk = ::OpenInputDesktop(0, FALSE, DESKTOP_WRITEOBJECTS | DESKTOP_READOBJECTS);
    if (!desk) return false;
    ::CloseDesktop(desk);
    return true;
}

bool BuildWin32Input(const net::InputEventMsg& e, INPUT& out) {
    out = {};
    switch (e.kind) {
        case 1: {  // keyboard
            out.type = INPUT_KEYBOARD;
            out.ki.wVk = static_cast<WORD>(e.code);
            out.ki.wScan = static_cast<WORD>(::MapVirtualKeyW(static_cast<UINT>(e.code), MAPVK_VK_TO_VSC));
            out.ki.dwFlags = e.pressed ? 0 : KEYEVENTF_KEYUP;
            out.ki.dwExtraInfo = kOrbitInjectedExtraInfo;
            if (e.code == VK_RCONTROL || e.code == VK_RMENU || (e.code >= VK_PRIOR && e.code <= VK_DELETE) ||
                e.code == VK_INSERT || e.code == VK_DIVIDE) {
                out.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
            }
            return true;
        }
        case 5: {  // keyboard by scan code (layout independent)
            out.type = INPUT_KEYBOARD;
            out.ki.wVk = 0;
            out.ki.wScan = static_cast<WORD>(e.code & 0xFF);
            out.ki.dwFlags = KEYEVENTF_SCANCODE | (e.pressed ? 0 : KEYEVENTF_KEYUP);
            out.ki.dwExtraInfo = kOrbitInjectedExtraInfo;
            if (e.code & net::kScanExtended) out.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
            return true;
        }
        case 2: {  // relative mouse move
            out.type = INPUT_MOUSE;
            out.mi.dx = e.x;
            out.mi.dy = e.y;
            out.mi.dwFlags = MOUSEEVENTF_MOVE;
            out.mi.dwExtraInfo = kOrbitInjectedExtraInfo;
            return true;
        }
        case 3: {  // mouse button 1..5
            out.type = INPUT_MOUSE;
            out.mi.dwExtraInfo = kOrbitInjectedExtraInfo;
            switch (e.code) {
                case 1: out.mi.dwFlags = e.pressed ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
                case 2: out.mi.dwFlags = e.pressed ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
                case 3: out.mi.dwFlags = e.pressed ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
                case 4:
                    out.mi.dwFlags = e.pressed ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                    out.mi.mouseData = XBUTTON1;
                    break;
                case 5:
                    out.mi.dwFlags = e.pressed ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                    out.mi.mouseData = XBUTTON2;
                    break;
                default: return false;
            }
            return true;
        }
        case 4: {  // wheel
            out.type = INPUT_MOUSE;
            out.mi.dwFlags = MOUSEEVENTF_WHEEL;
            out.mi.mouseData = static_cast<DWORD>(e.y);
            out.mi.dwExtraInfo = kOrbitInjectedExtraInfo;
            return true;
        }
        default: return false;
    }
}

}  // namespace

void InputInjector::EnableByLocalUser() {
    std::lock_guard lock(mutex_);
    policy_.EnableByLocalUser();
    ORBIT_LOG_INFO("input", "remote input authorised by local host user (hostLocked={})", policy_.HostLocked());
}

void InputInjector::DisableAndRelease() {
    std::lock_guard lock(mutex_);
    InjectAll(policy_.OnDisconnect());
}

void InputInjector::EmergencyStop() {
    std::lock_guard lock(mutex_);
    InjectAll(policy_.EmergencyStop());
    ORBIT_LOG_WARN("input", "remote input EMERGENCY STOP latched");
}

void InputInjector::SetHostLocked(bool locked) {
    std::lock_guard lock(mutex_);
    const auto rel = policy_.SetHostLocked(locked);
    if (!rel.empty()) InjectAll(rel);
    ORBIT_LOG_INFO("input", "remote input {} by host owner (released {} held remote input(s))",
                   locked ? "LOCKED" : "UNLOCKED", rel.size());
}

bool InputInjector::IsHostLocked() const {
    std::lock_guard lock(mutex_);
    return policy_.HostLocked();
}

void InputInjector::SetLocalPriorityMode(LocalInputPriorityMode mode, std::int64_t holdDurationUs) {
    std::lock_guard lock(mutex_);
    policy_.SetLocalPriorityMode(mode, holdDurationUs);
}

LocalInputPriorityMode InputInjector::PriorityMode() const {
    std::lock_guard lock(mutex_);
    return policy_.PriorityMode();
}

bool InputInjector::NotifyLocalPhysicalActivity(std::int64_t nowUs) {
    std::lock_guard lock(mutex_);
    if (policy_.PriorityMode() == LocalInputPriorityMode::ManualLockOnly) return false;
    if (!policy_.Enabled()) return false;
    const bool wasActive = !policy_.IsSuspendedByLocalActivity(nowUs);
    const auto rel = policy_.OnLocalPhysicalActivity(nowUs);
    if (!rel.empty()) InjectAll(rel);
    if (wasActive && (policy_.HostLocked() || policy_.IsSuspendedByLocalActivity(nowUs))) {
        ORBIT_LOG_INFO("input", "local physical input detected: remote input {} (released {} held remote input(s))",
                       policy_.HostLocked() ? "locked (manual unlock required)" : "temporarily suspended", rel.size());
        return true;
    }
    return false;
}

void InputInjector::SetLocalMousePriority(bool on, std::int64_t holdUs) {
    std::lock_guard lock(mutex_);
    policy_.SetLocalMousePriority(on, holdUs);
}

bool InputInjector::NotifyLocalMouse(std::int64_t nowUs) {
    std::lock_guard lock(mutex_);
    const bool was = policy_.IsPausedByLocalMouse(nowUs);
    const auto rel = policy_.OnLocalMouse(nowUs);
    if (!rel.empty()) InjectAll(rel);
    if (was || !policy_.IsPausedByLocalMouse(nowUs) || !policy_.Enabled()) return false;
    ORBIT_LOG_INFO("input", "local mouse has priority: remote mouse and keyboard paused (released {} held remote input(s))", rel.size());
    return true;
}

bool InputInjector::IsPausedByLocalMouse(std::int64_t nowUs) const {
    std::lock_guard lock(mutex_);
    return policy_.IsPausedByLocalMouse(nowUs);
}

std::int64_t InputInjector::LocalMousePauseEndUs() const {
    std::lock_guard lock(mutex_);
    return policy_.LocalMousePauseEndUs();
}

void InputInjector::SetActiveTarget(HWND targetWindow, TargetValidator isTargetForegroundValid, TargetValidator isAuthorizedWindow) {
    std::lock_guard lock(mutex_);
    if (targetWindow_ && targetWindow_ != targetWindow) InjectAll(policy_.SuspendFocusLoss());
    targetWindow_ = targetWindow;
    validator_ = std::move(isTargetForegroundValid);
    authorizedWindow_ = std::move(isAuthorizedWindow);
}

void InputInjector::ClearActiveTarget() {
    std::lock_guard lock(mutex_);
    InjectAll(policy_.SuspendFocusLoss());
    targetWindow_ = nullptr;
    validator_ = {};
    authorizedWindow_ = {};
}

bool InputInjector::BringTargetToForeground() const {
    std::lock_guard lock(mutex_);
    HWND target = targetWindow_;
    if (!target || !authorizedWindow_ || !authorizedWindow_(target)) return false;
    if (::IsIconic(target)) ::ShowWindowAsync(target, SW_RESTORE);
    return ::SetForegroundWindow(target) != FALSE;
}

bool InputInjector::IsDesktopAndTargetReadyLocked() const {
    if (!targetWindow_ || (!assumeDesktop_ && !::IsWindow(targetWindow_))) return false;
    if (!assumeDesktop_ && !IsInputDesktopWritable()) return false;
    if (validator_ && !validator_(targetWindow_)) return false;
    if (!validator_ && ::GetForegroundWindow() != targetWindow_) return false;
    return true;
}

Decision InputInjector::Deliver(const net::InputEventMsg& e, std::int64_t nowUs) {
    std::lock_guard lock(mutex_);
    ++counters_.received;
    auto count = [this](Decision d) {
        switch (d) {
            case Decision::Accept: ++counters_.accepted; break;
            case Decision::RejectDisabled:
            case Decision::RejectEmergencyStop: ++counters_.rejectedDisabled; break;
            case Decision::RejectHostLocked: ++counters_.rejectedLocked; break;
            case Decision::RejectLocalPriority: ++counters_.rejectedLocalPriority; break;
            case Decision::RejectFocusLost: ++counters_.rejectedFocus; break;
            case Decision::RejectForbiddenShortcut: ++counters_.rejectedShortcut; break;
            case Decision::RejectRateLimited: ++counters_.rejectedRate; break;
            case Decision::RejectInvalid: ++counters_.rejectedInvalid; break;
        }
        return d;
    };
    if (policy_.EmergencyLatched() || policy_.HostLocked() || !policy_.SessionAuthorized() ||
        policy_.IsSuspendedByLocalActivity(nowUs) || policy_.IsPausedByLocalMouse(nowUs)) {
        return count(policy_.Decide(e, nowUs));
    }
    if (!IsDesktopAndTargetReadyLocked()) {
        InjectAll(policy_.SuspendFocusLoss());
        return count(Decision::RejectFocusLost);
    }
    if (!assumeDesktop_ && ((e.kind == net::kInputMouseButton && e.pressed) || e.kind == net::kInputWheel)) {
        POINT point{};
        RECT client{};
        if (!::GetCursorPos(&point) || ::GetAncestor(::WindowFromPoint(point), GA_ROOT) != targetWindow_ ||
            !::ScreenToClient(targetWindow_, &point) || !::GetClientRect(targetWindow_, &client) || !::PtInRect(&client, point))
            return count(Decision::RejectFocusLost);
    }
    policy_.ResumeFocus();
    const Decision d = count(policy_.Decide(e, nowUs));
    if (d == Decision::Accept) {
        InjectEvent(e);
    } else if (d == Decision::RejectForbiddenShortcut) {
        ORBIT_LOG_WARN("input", "blocked OS-escape or privileged shortcut");
    }
    return d;
}

bool InputInjector::CheckFocusAndCleanup() {
    std::lock_guard lock(mutex_);
    if (!pendingReleases_.empty()) InjectAll({});
    if (!policy_.Enabled()) return false;
    if (!IsDesktopAndTargetReadyLocked()) {
        const auto rel = policy_.SuspendFocusLoss();
        if (!rel.empty()) {
            InjectAll(rel);
            ORBIT_LOG_INFO("input", "focus lost or desktop locked: suspended input and released {} key(s)", rel.size());
        }
        return false;
    }
    policy_.ResumeFocus();
    return true;
}

bool InputInjector::Enabled() const {
    std::lock_guard lock(mutex_);
    return policy_.Enabled();
}

bool InputInjector::SessionAuthorized() const {
    std::lock_guard lock(mutex_);
    return policy_.SessionAuthorized();
}

std::size_t InputInjector::PressedCount() const {
    std::lock_guard lock(mutex_);
    return policy_.PressedCount();
}

void InputInjector::ObserveLocalButton(UINT vk, bool down) {
    std::lock_guard lock(mutex_);
    if (down) localDown_.insert(vk);
    else localDown_.erase(vk);
}

void InputInjector::InjectEvent(const net::InputEventMsg& e) {
    INPUT in{};
    if (!BuildWin32Input(e, in)) return;
    UINT vk = 0;
    if (e.kind == net::kInputKeyVk) vk = e.code;
    if (e.kind == net::kInputKeyScan) {
        const UINT scan = (e.code & 0xff) | ((e.code & net::kScanExtended) ? 0xe000 : 0);
        vk = ::MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX);
    }
    if (e.kind == net::kInputMouseButton) {
        constexpr UINT buttons[]{0, VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};
        vk = buttons[e.code];
    }
    if (vk == VK_SHIFT) vk = VK_LSHIFT;
    if (vk == VK_MENU) vk = VK_LMENU;
    if (vk == VK_CONTROL) vk = VK_LCONTROL;
    if (vk) {
        if (!e.pressed && !injectedDown_.contains(vk)) return;
        if (localDown_.contains(vk) || (e.pressed && !injectedDown_.contains(vk) &&
                                        !sink_ && (::GetAsyncKeyState(vk) & 0x8000))) {
            if (!e.pressed) {
                injectedDown_.erase(vk);
                pendingReleases_.erase(vk);
            }
            return;
        }
    }
    const UINT sent = sink_ ? sink_(in) : ::SendInput(1, &in, sizeof(INPUT));
    if (sent == 1) {
        ++counters_.injected;
        pendingReleases_.erase(vk);
        if (vk && e.pressed) injectedDown_.insert(vk);
        else if (vk) injectedDown_.erase(vk);
    } else {
        counters_.lastInjectError = ::GetLastError();
        if (vk && !e.pressed) pendingReleases_[vk] = e;
        ++counters_.injectFailures;
        if (counters_.injectFailures == 1 || counters_.injectFailures % 500 == 0) {
            ORBIT_LOG_WARN("input", "SendInput was refused by Windows ({} time(s), last error {})", counters_.injectFailures,
                           counters_.lastInjectError);
        }
    }
}

void InputInjector::SetSinkForTesting(Sink sink, bool assumeDesktop) {
    std::lock_guard lock(mutex_);
    sink_ = std::move(sink);
    assumeDesktop_ = assumeDesktop;
}

InputCounters InputInjector::Counters() const {
    std::lock_guard lock(mutex_);
    return counters_;
}

void InputInjector::ResetCounters() {
    std::lock_guard lock(mutex_);
    counters_ = {};
}

net::InputState InputInjector::CurrentState(bool gameRunning, bool targetElevatedAboveHost, std::int64_t nowUs, std::uint64_t* activeGeneration) const {
    std::lock_guard lock(mutex_);
    const std::int64_t t = nowUs > 0 ? nowUs : NowUs();
    if (policy_.EmergencyLatched()) return net::InputState::EmergencyStop;
    if (policy_.HostLocked()) return net::InputState::LockedByHost;
    if (!policy_.SessionAuthorized()) return net::InputState::Disabled;
    if (policy_.IsSuspendedByLocalActivity(t) || policy_.IsPausedByLocalMouse(t)) return net::InputState::SuspendedLocalActivity;
    if (!gameRunning || !targetWindow_) return net::InputState::WaitingForGame;
    if (!assumeDesktop_ && !IsInputDesktopWritable()) return net::InputState::SecureDesktop;
    if (targetElevatedAboveHost) return net::InputState::BlockedByWindows;
    if (!IsDesktopAndTargetReadyLocked()) {
        if (!assumeDesktop_) {
            DWORD pid = 0;
            if (HWND fg = ::GetForegroundWindow()) ::GetWindowThreadProcessId(fg, &pid);
            if (pid != 0) {
                wchar_t path[MAX_PATH]{};
                DWORD n = MAX_PATH;
                if (HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                    if (::QueryFullProcessImageNameW(h, 0, path, &n)) {
                        std::wstring_view p(path, n);
                        const auto slash = p.find_last_of(L'\\');
                        const auto name = slash == std::wstring_view::npos ? p : p.substr(slash + 1);
                        if (::CompareStringOrdinal(name.data(), static_cast<int>(name.size()), L"OrbitStreamClient.exe", -1, TRUE) ==
                            CSTR_EQUAL) {
                            ::CloseHandle(h);
                            return net::InputState::ClientForeground;
                        }
                    }
                    ::CloseHandle(h);
                }
            }
        }
        return net::InputState::WaitingForFocus;
    }
    if (counters_.injectFailures > 0 && counters_.injected == 0) return net::InputState::BlockedByWindows;
    if (activeGeneration) *activeGeneration = policy_.Generation();
    return net::InputState::Active;
}

void InputInjector::InjectAll(const std::vector<net::InputEventMsg>& events) {
    auto pending = std::move(pendingReleases_);
    pendingReleases_.clear();
    for (const auto& [vk, release] : pending) InjectEvent(release);
    for (const auto& ev : events) InjectEvent(ev);
}

}  // namespace orbit::input

namespace orbit::input {

GamepadGate InputInjector::GamepadGateNow(std::int64_t nowUs) const {
    std::lock_guard lock(mutex_);
    if (policy_.EmergencyLatched() || !policy_.SessionAuthorized()) return GamepadGate::Disabled;
    if (policy_.HostLocked()) return GamepadGate::Locked;
    if (policy_.IsSuspendedByLocalActivity(nowUs)) return GamepadGate::LocalPriority;
    if (!IsDesktopAndTargetReadyLocked()) return GamepadGate::Unfocused;
    return GamepadGate::Allowed;
}

}  // namespace orbit::input
