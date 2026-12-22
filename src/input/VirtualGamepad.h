#pragma once

// R6.0 Host-side virtual Xbox 360 controllers.
//
// IVirtualGamepadBackend is the injection surface. ViGEmGamepadBackend loads ViGEmClient.dll at run time (next to
// OrbitStreamHost.exe, System32 or an absolute PATH directory) and talks to the ViGEmBus kernel driver through its
// small C ABI. Nothing is linked, downloaded or installed: without the DLL or the driver the backend reports
// "unavailable" once and the Host keeps working (keyboard/mouse are a separate path). MockVirtualGamepadBackend is
// used by the tests.
//
// VirtualGamepadManager owns a backend and applies the Host's security gates: a packet is injected only when the
// coordinator says remote input is authorised, not locked (Emergency Lock / host lock), not suspended for local
// activity and the game window is focused. Otherwise it is rejected and every plugged controller is neutralised
// (all buttons released, triggers 0, sticks centred). Disconnect / session end / shutdown unplug everything.

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "network/Protocol.h"

namespace orbit::input {

struct GamepadReport {  // XUSB_REPORT / XINPUT_GAMEPAD layout
    std::uint16_t buttons = 0;
    std::uint8_t leftTrigger = 0, rightTrigger = 0;
    std::int16_t thumbLX = 0, thumbLY = 0, thumbRX = 0, thumbRY = 0;
    [[nodiscard]] bool IsNeutral() const noexcept {
        return buttons == 0 && leftTrigger == 0 && rightTrigger == 0 && thumbLX == 0 && thumbLY == 0 && thumbRX == 0 &&
               thumbRY == 0;
    }
    friend bool operator==(const GamepadReport&, const GamepadReport&) = default;
};
[[nodiscard]] GamepadReport ToReport(const net::GamepadStateV2Msg& m) noexcept;

// slot, large motor, small motor (0..255)
using RumbleSink = std::function<void(int slot, std::uint8_t largeMotor, std::uint8_t smallMotor)>;

class IVirtualGamepadBackend {
public:
    virtual ~IVirtualGamepadBackend() = default;
    // Idempotent. false = not usable (missing DLL / driver); Status() says why.
    virtual bool Initialize() = 0;
    [[nodiscard]] virtual bool Available() const = 0;
    [[nodiscard]] virtual std::string Status() const = 0;
    virtual bool Plug(int slot) = 0;
    virtual bool Update(int slot, const GamepadReport& report) = 0;
    virtual void Unplug(int slot) = 0;
    // May be called from a backend thread; never while the backend holds its own lock.
    virtual void SetRumbleSink(RumbleSink sink) = 0;
};

// Loads ViGEmClient.dll dynamically. dllDirectoryOverride (tests): look only there.
[[nodiscard]] std::unique_ptr<IVirtualGamepadBackend> CreateViGEmGamepadBackend(std::wstring dllDirectoryOverride = {});

class MockVirtualGamepadBackend final : public IVirtualGamepadBackend {
public:
    explicit MockVirtualGamepadBackend(bool available = true) : available_(available) {}
    bool Initialize() override { return available_; }
    [[nodiscard]] bool Available() const override { return available_; }
    [[nodiscard]] std::string Status() const override { return available_ ? "mock ready" : "mock unavailable"; }
    bool Plug(int slot) override;
    bool Update(int slot, const GamepadReport& report) override;
    void Unplug(int slot) override;
    void SetRumbleSink(RumbleSink sink) override;

    // Test helpers.
    void EmitRumble(int slot, std::uint8_t largeMotor, std::uint8_t smallMotor);  // as if a game sent force feedback
    [[nodiscard]] bool IsPlugged(int slot) const;
    [[nodiscard]] GamepadReport Last(int slot) const;
    [[nodiscard]] int Updates() const;
    [[nodiscard]] int Plugs() const;
    [[nodiscard]] int Unplugs() const;

private:
    const bool available_;
    mutable std::mutex mu_;
    std::array<bool, 4> plugged_{};
    std::array<GamepadReport, 4> last_{};
    int updates_ = 0, plugs_ = 0, unplugs_ = 0;
    RumbleSink sink_;
};

enum class GamepadGate : std::uint8_t {
    Allowed = 0,
    Disabled,       // no session / remote input not authorised / emergency stop
    Locked,         // host input lock (Ctrl+Shift+F12 / emergency lock shortcut)
    LocalPriority,  // suspended because the local user is using the Host
    Unfocused,      // game window not in the foreground / secure desktop
};
[[nodiscard]] std::string_view ToString(GamepadGate g) noexcept;

struct GamepadCounters {
    std::uint32_t received = 0, injected = 0, rejected = 0;
    std::uint32_t rejectedGate = 0, rejectedInvalid = 0, rejectedRate = 0, rejectedUnavailable = 0, rejectedStale = 0;
    std::uint32_t neutralizations = 0, rumbleForwarded = 0;
    std::uint8_t connectedSlots = 0;  // bitmask
    [[nodiscard]] int ConnectedCount() const noexcept;
};

class VirtualGamepadManager {
public:
    explicit VirtualGamepadManager(std::unique_ptr<IVirtualGamepadBackend> backend);
    ~VirtualGamepadManager();  // unplugs everything
    VirtualGamepadManager(const VirtualGamepadManager&) = delete;
    VirtualGamepadManager& operator=(const VirtualGamepadManager&) = delete;

    // Rumble from the backend is forwarded only for plugged slots while the gate is open.
    void SetRumbleHandler(std::function<void(const net::GamepadRumbleMsg&)> handler);

    enum class Result : std::uint8_t { Injected, Unplugged, RejectedGate, RejectedInvalid, RejectedRate, RejectedUnavailable, RejectedStale };
    Result Apply(const net::GamepadStateV2Msg& msg, GamepadGate gate, std::int64_t nowUs);
    // Malformed payload seen by the transport (counted as received + rejected).
    void CountMalformed();

    void NeutralizeAll();  // plugged controllers stay plugged, all inputs released
    void UnplugAll();      // neutral + unplug (disconnect, session end, shutdown)
    void ResetCounters();  // per session (plugged state is kept)

    [[nodiscard]] GamepadCounters Counters() const;
    [[nodiscard]] bool BackendAvailable() const;
    [[nodiscard]] std::string BackendStatus() const;
    [[nodiscard]] net::GamepadHostStatusMsg HostStatus(GamepadGate gate) const;

    static constexpr double kMaxRatePerSlot = 500.0;  // messages / s (client polls at <= 250 Hz)
    static constexpr double kBurstPerSlot = 64.0;

private:
    void NeutralizeLocked();
    void UnplugLocked();
    void OnBackendRumble(int slot, std::uint8_t largeMotor, std::uint8_t smallMotor);

    mutable std::mutex mu_;
    std::unique_ptr<IVirtualGamepadBackend> backend_;
    bool available_ = false;
    GamepadCounters counters_;
    std::array<bool, 4> plugged_{};
    std::array<GamepadReport, 4> current_{};
    std::array<std::uint32_t, 4> lastSeq_{};
    std::array<bool, 4> haveSeq_{};
    std::array<double, 4> tokens_{};
    std::array<std::int64_t, 4> tokenUs_{};
    std::array<std::atomic<bool>, 4> rumbleOpen_{};  // read on the backend's notification thread
    std::array<std::atomic<std::uint16_t>, 4> lastRumble_{};  // large << 8 | small last forwarded (duplicates dropped)
    std::mutex rumbleMu_;
    std::function<void(const net::GamepadRumbleMsg&)> rumbleHandler_;
    std::atomic<std::uint32_t> rumbleForwarded_{0};
};

}  // namespace orbit::input
