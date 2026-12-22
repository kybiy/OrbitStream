#pragma once

// R6.0 Client-side Xbox controller support.
//
// GamepadReader loads XInput at run time from System32 (xinput1_4.dll, then xinput9_1_0.dll): no import library and
// no SDK at build time, and a missing DLL only means "no controller support". It polls up to 4 slots; empty slots are
// re-probed once a second (XInputGetState on an empty slot is slow), which is also how hot-plug is detected.
//
// GamepadForwarder is the pure policy: given the polled pads and whether forwarding is allowed right now (streaming,
// remote input enabled by the Host and the Client window focused), it produces the GamepadState v2 messages to send:
// changes immediately, a low-rate keepalive, a neutral state as soon as forwarding stops (never stuck buttons), and
// "disconnected" for unplugged pads.

#include <windows.h>
#include <Xinput.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "input/VirtualGamepad.h"
#include "network/Protocol.h"

namespace orbit::input {

struct PadSample {
    bool connected = false;
    GamepadReport report;
};
using PadArray = std::array<PadSample, 4>;

class GamepadReader {
public:
    using GetStateFn = DWORD(WINAPI*)(DWORD userIndex, XINPUT_STATE* state);
    using SetStateFn = DWORD(WINAPI*)(DWORD userIndex, XINPUT_VIBRATION* vibration);

    GamepadReader();                                  // system XInput (System32 only)
    GamepadReader(GetStateFn get, SetStateFn set);    // tests: injected functions, no DLL
    ~GamepadReader();                                 // motors off, DLL released
    GamepadReader(const GamepadReader&) = delete;
    GamepadReader& operator=(const GamepadReader&) = delete;

    [[nodiscard]] bool Available() const noexcept { return get_ != nullptr; }
    [[nodiscard]] const std::wstring& DllName() const noexcept { return dllName_; }

    PadArray Poll(std::int64_t nowUs);
    void SetRumble(int slot, std::uint8_t largeMotor, std::uint8_t smallMotor);
    void StopAllRumble();
    [[nodiscard]] int ConnectedCount() const noexcept;

    static constexpr std::int64_t kEmptySlotProbeUs = 1'000'000;

private:
    HMODULE dll_ = nullptr;
    std::wstring dllName_;
    GetStateFn get_ = nullptr;
    SetStateFn set_ = nullptr;
    std::array<bool, 4> connected_{};
    std::array<std::int64_t, 4> nextProbeUs_{};
    std::array<bool, 4> rumbling_{};
};

// Radial deadzone (percent of full deflection, 0 = exact pass-through) applied to both sticks.
[[nodiscard]] GamepadReport ApplyRadialDeadzone(const GamepadReport& r, int deadzonePercent) noexcept;

class GamepadForwarder {
public:
    struct Options {
        int deadzonePercent = 0;
        std::int64_t keepaliveUs = 500'000;
    };
    GamepadForwarder() = default;
    explicit GamepadForwarder(Options o) : opt_(o) {}

    // active = streaming + remote input enabled/unlocked by the Host + Client window focused + setting on.
    std::vector<net::GamepadStateV2Msg> Tick(const PadArray& pads, bool active, std::int64_t nowUs);
    // Neutral state for every forwarded pad that is not neutral (focus loss, input paused, overlay, ...).
    std::vector<net::GamepadStateV2Msg> Neutralize(std::int64_t nowUs);
    // "Disconnected" for every forwarded pad (session end): the Host unplugs its virtual controllers.
    std::vector<net::GamepadStateV2Msg> DisconnectAll();
    void Reset();  // new session

    [[nodiscard]] int ForwardedCount() const noexcept;  // slots the Host currently sees as connected
    [[nodiscard]] std::uint64_t Sent() const noexcept { return sent_; }
    [[nodiscard]] std::uint64_t Neutralizations() const noexcept { return neutralizations_; }

private:
    net::GamepadStateV2Msg Make(int slot, bool connected, const GamepadReport& r);
    struct Slot {
        bool forwarded = false;  // the Host was told this slot is connected
        GamepadReport last;
        std::int64_t lastSentUs = 0;
    };
    Options opt_;
    std::array<Slot, 4> slots_{};
    std::uint32_t seq_ = 0;
    std::uint64_t sent_ = 0, neutralizations_ = 0;
};

}  // namespace orbit::input
