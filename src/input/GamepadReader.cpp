#include "input/GamepadReader.h"

#include <algorithm>
#include <cmath>

#include "core/Log.h"

namespace orbit::input {

GamepadReader::GamepadReader() {
    for (const wchar_t* name : {L"xinput1_4.dll", L"xinput9_1_0.dll"}) {
        dll_ = ::LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll_) continue;
        get_ = reinterpret_cast<GetStateFn>(reinterpret_cast<void*>(::GetProcAddress(dll_, "XInputGetState")));
        set_ = reinterpret_cast<SetStateFn>(reinterpret_cast<void*>(::GetProcAddress(dll_, "XInputSetState")));
        if (get_) {
            dllName_ = name;
            break;
        }
        ::FreeLibrary(dll_);
        dll_ = nullptr;
        set_ = nullptr;
    }
    if (!get_) ORBIT_LOG_INFO("gamepad", "XInput not available on this PC: controller support disabled");
}

GamepadReader::GamepadReader(GetStateFn get, SetStateFn set) : dllName_(L"test"), get_(get), set_(set) {}

GamepadReader::~GamepadReader() {
    StopAllRumble();
    if (dll_) ::FreeLibrary(dll_);
}

PadArray GamepadReader::Poll(std::int64_t nowUs) {
    PadArray out{};
    if (!get_) return out;
    for (DWORD i = 0; i < 4; ++i) {
        if (!connected_[i] && nowUs < nextProbeUs_[i]) continue;  // empty slot: probe at most once a second
        XINPUT_STATE st{};
        const DWORD rc = get_(i, &st);
        if (rc != ERROR_SUCCESS) {
            if (connected_[i]) ORBIT_LOG_INFO("gamepad", "controller {} disconnected", i);
            connected_[i] = false;
            rumbling_[i] = false;
            nextProbeUs_[i] = nowUs + kEmptySlotProbeUs;
            continue;
        }
        if (!connected_[i]) ORBIT_LOG_INFO("gamepad", "controller {} connected", i);
        connected_[i] = true;
        out[i].connected = true;
        out[i].report.buttons = static_cast<std::uint16_t>(st.Gamepad.wButtons & net::kGamepadValidButtons);
        out[i].report.leftTrigger = st.Gamepad.bLeftTrigger;
        out[i].report.rightTrigger = st.Gamepad.bRightTrigger;
        out[i].report.thumbLX = st.Gamepad.sThumbLX;
        out[i].report.thumbLY = st.Gamepad.sThumbLY;
        out[i].report.thumbRX = st.Gamepad.sThumbRX;
        out[i].report.thumbRY = st.Gamepad.sThumbRY;
    }
    return out;
}

void GamepadReader::SetRumble(int slot, std::uint8_t largeMotor, std::uint8_t smallMotor) {
    if (!set_ || slot < 0 || slot >= 4 || !connected_[slot]) return;
    const bool on = largeMotor != 0 || smallMotor != 0;
    if (!on && !rumbling_[slot]) return;
    XINPUT_VIBRATION v{static_cast<WORD>(largeMotor * 257u), static_cast<WORD>(smallMotor * 257u)};
    if (set_(static_cast<DWORD>(slot), &v) == ERROR_SUCCESS) rumbling_[slot] = on;
}

void GamepadReader::StopAllRumble() {
    if (!set_) return;
    for (int i = 0; i < 4; ++i) {
        if (!rumbling_[i]) continue;
        XINPUT_VIBRATION v{0, 0};
        (void)set_(static_cast<DWORD>(i), &v);
        rumbling_[i] = false;
    }
}

int GamepadReader::ConnectedCount() const noexcept {
    return static_cast<int>(std::count(connected_.begin(), connected_.end(), true));
}

GamepadReport ApplyRadialDeadzone(const GamepadReport& r, int deadzonePercent) noexcept {
    if (deadzonePercent <= 0) return r;
    const double dz = std::clamp(deadzonePercent, 0, 90) / 100.0 * 32767.0;
    auto stick = [dz](std::int16_t& x, std::int16_t& y) {
        const double fx = x, fy = y;
        const double mag = std::sqrt(fx * fx + fy * fy);
        if (mag <= dz) {
            x = 0;
            y = 0;
            return;
        }
        const double scaled = std::min(32767.0, (mag - dz) / (32767.0 - dz) * 32767.0);
        const double k = scaled / mag;
        x = static_cast<std::int16_t>(std::clamp(std::lround(fx * k), -32768L, 32767L));
        y = static_cast<std::int16_t>(std::clamp(std::lround(fy * k), -32768L, 32767L));
    };
    GamepadReport out = r;
    stick(out.thumbLX, out.thumbLY);
    stick(out.thumbRX, out.thumbRY);
    return out;
}

net::GamepadStateV2Msg GamepadForwarder::Make(int slot, bool connected, const GamepadReport& r) {
    net::GamepadStateV2Msg m;
    m.slot = static_cast<std::uint8_t>(slot);
    m.connected = connected;
    m.buttons = r.buttons;
    m.leftTrigger = r.leftTrigger;
    m.rightTrigger = r.rightTrigger;
    m.thumbLX = r.thumbLX;
    m.thumbLY = r.thumbLY;
    m.thumbRX = r.thumbRX;
    m.thumbRY = r.thumbRY;
    if (++seq_ == 0) seq_ = 1;  // 0 means "no sequence" (legacy payload)
    m.seq = seq_;
    ++sent_;
    return m;
}

std::vector<net::GamepadStateV2Msg> GamepadForwarder::Tick(const PadArray& pads, bool active, std::int64_t nowUs) {
    if (!active) return Neutralize(nowUs);
    std::vector<net::GamepadStateV2Msg> out;
    for (int s = 0; s < 4; ++s) {
        Slot& sl = slots_[s];
        if (pads[s].connected) {
            const GamepadReport r = ApplyRadialDeadzone(pads[s].report, opt_.deadzonePercent);
            if (!sl.forwarded || r != sl.last || nowUs - sl.lastSentUs >= opt_.keepaliveUs) {
                out.push_back(Make(s, true, r));
                sl.forwarded = true;
                sl.last = r;
                sl.lastSentUs = nowUs;
            }
        } else if (sl.forwarded) {
            out.push_back(Make(s, false, {}));
            sl = {};
        }
    }
    return out;
}

std::vector<net::GamepadStateV2Msg> GamepadForwarder::Neutralize(std::int64_t nowUs) {
    std::vector<net::GamepadStateV2Msg> out;
    for (int s = 0; s < 4; ++s) {
        Slot& sl = slots_[s];
        if (!sl.forwarded || sl.last.IsNeutral()) continue;
        out.push_back(Make(s, true, {}));
        sl.last = {};
        sl.lastSentUs = nowUs;
    }
    if (!out.empty()) ++neutralizations_;
    return out;
}

std::vector<net::GamepadStateV2Msg> GamepadForwarder::DisconnectAll() {
    std::vector<net::GamepadStateV2Msg> out;
    for (int s = 0; s < 4; ++s) {
        if (!slots_[s].forwarded) continue;
        out.push_back(Make(s, false, {}));
        slots_[s] = {};
    }
    return out;
}

void GamepadForwarder::Reset() {
    slots_ = {};
    seq_ = 0;
}

int GamepadForwarder::ForwardedCount() const noexcept {
    int n = 0;
    for (const auto& s : slots_) n += s.forwarded ? 1 : 0;
    return n;
}

}  // namespace orbit::input
