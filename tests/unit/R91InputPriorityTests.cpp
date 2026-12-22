// R9.1 automatic local mouse priority. Offline: raw mouse packets are plain structs and SendInput is replaced by a counting
// sink, so no real input is read or injected and no hook is installed.
#include "LoopbackHarness.h"

#include <Xinput.h>

#include "client/ClientSettings.h"
#include "host/LocalInputPriority.h"
#include "input/VirtualGamepad.h"

namespace orbit {
namespace {

using namespace orbit::testing;
using host::RawMouseSample;
using input::Decision;

const HANDLE kMouse = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(0x51));

RawMouseSample Move(LONG x, LONG y, HANDLE device = kMouse) { return {device, 0, 0, 0, x, y}; }
RawMouseSample Press(USHORT flags, HANDLE device = kMouse) { return {device, 0, 0, flags, 0, 0}; }

TEST(R91InputPriority, SyntheticAndTaggedPacketsNeverCount) {
    host::LocalMouseDetector d;
    for (int i = 0; i < 200; ++i) {
        EXPECT_FALSE(d.OnSample(Move(500, 500, nullptr), i * 1000));
        EXPECT_FALSE(d.OnSample(Press(RI_MOUSE_LEFT_BUTTON_DOWN, nullptr), i * 1000));
        EXPECT_FALSE(d.OnSample(Press(RI_MOUSE_WHEEL, nullptr), i * 1000));
        auto tagged = Move(500, 500);
        tagged.extraInfo = input::kOrbitInjectedExtraInfo;
        EXPECT_FALSE(d.OnSample(tagged, i * 1000));
        EXPECT_FALSE(d.OnSample(Move(0, 0), i * 1000));  // physical packet without any activity
    }
}

TEST(R91InputPriority, DeadzoneIgnoresVibrationAndSlowDrift) {
    host::LocalMouseDetector d;
    std::int64_t t = 0;
    for (int i = 0; i < 5000; ++i) EXPECT_FALSE(d.OnSample(Move(i % 2 ? 3 : -3, i % 3 ? 1 : -2), t += 1000)) << i;  // subwoofer
    t += 1'000'000;
    for (int i = 0; i < 100; ++i) EXPECT_FALSE(d.OnSample(Move(1, 0), t += 50'000)) << i;  // 20 counts/s
    t += 1'000'000;
    EXPECT_FALSE(d.OnSample(Move(13, 0), t));
    EXPECT_FALSE(d.OnSample(Move(13, 0), t + 300'000));  // a new window
    EXPECT_TRUE(d.OnSample(Move(1, 0), t + 310'000));    // 14 inside it
    EXPECT_TRUE(d.OnSample(Move(10, 10), t + 2'000'000));
}

TEST(R91InputPriority, ButtonsAndWheelCountAtOnce) {
    host::LocalMouseDetector d;
    std::int64_t t = 0;
    for (const int f : {RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_BUTTON_4_DOWN,
                           RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_WHEEL, RI_MOUSE_HWHEEL}) {
        EXPECT_TRUE(d.OnSample(Press(static_cast<USHORT>(f)), t += 1)) << f;
    }
}

TEST(R91InputPriority, AbsolutePointersUseTheDistanceMoved) {
    host::LocalMouseDetector d;
    auto at = [](LONG x) { return RawMouseSample{kMouse, 0, MOUSE_MOVE_ABSOLUTE, 0, x, 30000}; };
    EXPECT_FALSE(d.OnSample(at(30000), 1000));  // the first packet is only a reference
    EXPECT_FALSE(d.OnSample(at(30010), 2000));
    EXPECT_TRUE(d.OnSample(at(33000), 3000));
}

TEST(R91InputPriority, CooldownRestartsWithEveryMovementAndTheHostLockAlwaysWins) {
    input::InputPolicy p;
    p.EnableByLocalUser();
    net::InputEventMsg key{1, 'W', 0, 0, 1};
    EXPECT_TRUE(p.OnLocalMouse(1).empty());
    EXPECT_FALSE(p.IsPausedByLocalMouse(2)) << "off until configured";
    p.SetLocalMousePriority(true);
    ASSERT_EQ(p.Decide(key, 10), Decision::Accept);
    const auto released = p.OnLocalMouse(1'000'000);
    ASSERT_EQ(released.size(), 1u);  // the held key goes up in the game
    EXPECT_EQ(released[0].pressed, 0u);
    EXPECT_EQ(p.Decide(key, 1'000'001), Decision::RejectLocalPriority);
    (void)p.OnLocalMouse(3'500'000);
    EXPECT_EQ(p.Decide(key, 6'400'000), Decision::RejectLocalPriority);  // 3 s after the LAST use
    key.generation = p.Generation();
    EXPECT_EQ(p.Decide(key, 6'500'000), Decision::Accept);
    // Emergency lock during a pause: the cooldown ends, the lock does not.
    (void)p.OnLocalMouse(7'000'000);
    (void)p.SetHostLocked(true);
    EXPECT_FALSE(p.IsPausedByLocalMouse(7'100'000));
    for (const std::int64_t t : {7'100'000LL, 10'000'001LL, 900'000'000LL}) {
        key.generation = p.Generation();
        EXPECT_EQ(p.Decide(key, t), Decision::RejectHostLocked) << t;
    }
    (void)p.SetHostLocked(false);
    key.generation = p.Generation();
    EXPECT_EQ(p.Decide(key, 900'000'001), Decision::Accept);
    // Switched off in the middle of a pause.
    (void)p.OnLocalMouse(901'000'000);
    p.SetLocalMousePriority(false);
    key.generation = p.Generation();
    EXPECT_EQ(p.Decide(key, 901'000'001), Decision::Accept);
}

TEST(R91InputPriority, SettingDefaultsOnAndParses) {
    HostConfig c;
    EXPECT_TRUE(c.localMousePriority);
    EXPECT_EQ(c.localMouseCooldownMs, 3000u);
    ASSERT_TRUE(ApplyHostSetting(c, "local_mouse_priority", "false").has_value());
    EXPECT_FALSE(c.localMousePriority);
    ASSERT_TRUE(ApplyHostSetting(c, "local_mouse_cooldown_ms", "1500").has_value());
    EXPECT_EQ(c.localMouseCooldownMs, 1500u);
    EXPECT_FALSE(ApplyHostSetting(c, "local_mouse_cooldown_ms", "5").has_value());
}

// The whole path over the wire: Client input and gamepad -> StreamServer -> coordinator, with the Host mouse in between.
TEST(R91InputPriority, SessionPausesMouseAndKeyboardKeepsTheGamepadAndResumesByItself) {
    DataDirSandbox sandbox("r91-mouse");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47936, [](HostConfig& c) { c.localMouseCooldownMs = 700; });
    h.closeDelay = 20ms;
    auto backend = std::make_unique<input::MockVirtualGamepadBackend>(true);
    auto* mock = backend.get();
    h.coord->SetGamepadBackendForTesting(std::move(backend));
    ASSERT_TRUE(h.server->Start().has_value());
    Peer c;
    std::mutex mu;
    net::InputDiagnosticsMsg diag;
    c.onOther = [&](const net::Message& m) {
        if (m.header.type != net::MessageType::InputDiagnostics) return;
        if (auto d = net::DecodeInputDiagnostics(m.payload)) {
            std::lock_guard lock(mu);
            diag = *d;
        }
    };
    auto state = [&] { std::lock_guard lock(mu); return diag; };
    ASSERT_TRUE(c.Connect(h, "r91-mouse"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 3000));
    ASSERT_TRUE(c.SendPrefs(client::PreferenceFlags(client::ParseSettings("prefer_udp_transport = false\n"))));
    ASSERT_TRUE(WaitFor([&] { return h.server->ClientSupportsGamepad(); }, 3000));
    ASSERT_TRUE(c.Launch());
    ASSERT_TRUE(WaitFor([&] { return h.coord->SessionState() == net::GameSessionState::Playing; }, 3000));
    // The target seam also replaces SendInput by a counter.
    auto injected = [&] { return h.coord->InputDiagnostics().injected; };
    h.coord->SetInputTargetForTesting(reinterpret_cast<HWND>(static_cast<std::uintptr_t>(0x9191)), [](HWND) { return true; });
    h.coord->SetHostInputLocked(false);  // publishes the state
    ASSERT_TRUE(WaitFor([&] { return state().state == net::InputState::Active; }, 2000));

    std::uint32_t seq = 1;
    auto send = [&](net::InputEventMsg e) {
        e.generation = state().generation;
        return c.ch->Send(net::MessageType::InputEvent, net::Encode(e)).has_value();
    };
    auto pad = [&](std::uint16_t buttons) {
        net::GamepadStateV2Msg g;
        g.connected = true;
        g.seq = seq++;
        g.buttons = buttons;
        return c.ch->Send(net::MessageType::GamepadState, net::Encode(g)).has_value();
    };
    ASSERT_TRUE(send({net::kInputMouseMove, 0, 5, 5, 0}));
    ASSERT_TRUE(WaitFor([&] { return injected() == 1u; }, 2000));

    // The remote mouse itself comes back as a packet without a device: nothing happens.
    EXPECT_FALSE(h.coord->OnLocalMouseSample(Move(300, 300, nullptr), NowUs()));
    EXPECT_FALSE(h.coord->LocalMouseHasPriority());

    EXPECT_TRUE(h.coord->OnLocalMouseSample(Move(40, 0), NowUs()));
    EXPECT_FALSE(h.coord->OnLocalMouseSample(Move(40, 0), NowUs())) << "already paused";
    EXPECT_TRUE(h.coord->LocalMouseHasPriority());
    EXPECT_EQ(h.coord->LocalMousePauses(), 1u);
    ASSERT_TRUE(WaitFor([&] { return state().state == net::InputState::SuspendedLocalActivity; }, 500));
    const auto rejected = h.coord->InputDiagnostics().rejectedLocalPriority;
    ASSERT_TRUE(send({net::kInputMouseMove, 0, 5, 5, 0}));
    ASSERT_TRUE(send({net::kInputKeyVk, 'W', 0, 0, 1}));
    ASSERT_TRUE(WaitFor([&] { return h.coord->InputDiagnostics().rejectedLocalPriority == rejected + 2; }, 500));
    EXPECT_EQ(injected(), 1u);
    ASSERT_TRUE(pad(XINPUT_GAMEPAD_A));
    EXPECT_TRUE(WaitFor([&] { return mock->IsPlugged(0) && mock->Last(0).buttons == XINPUT_GAMEPAD_A; }, 500));
    EXPECT_EQ(h.coord->CurrentGamepadGate(), input::GamepadGate::Allowed);

    // The client hears about the end of the pause at once, without a click on either side.
    const std::int64_t last = NowUs();
    (void)h.coord->OnLocalMouseSample(Press(RI_MOUSE_WHEEL), last);
    ASSERT_TRUE(WaitFor([&] { return state().state == net::InputState::Active; }, 3000));
    const auto took = NowUs() - last;
    EXPECT_GE(took, 690'000);
    EXPECT_LT(took, 1'500'000);
    ASSERT_TRUE(send({net::kInputMouseMove, 0, 5, 5, 0}));
    EXPECT_TRUE(WaitFor([&] { return injected() == 2u; }, 2000));

    // Switched off: the Host mouse no longer pauses anything.
    auto cfg = h.cfg;
    cfg.localMousePriority = false;
    h.coord->UpdateConfig(cfg);
    EXPECT_FALSE(h.coord->OnLocalMouseSample(Press(RI_MOUSE_LEFT_BUTTON_DOWN), NowUs()));
    EXPECT_FALSE(h.coord->LocalMouseHasPriority());
    ASSERT_TRUE(send({net::kInputMouseMove, 0, 5, 5, 0}));
    EXPECT_TRUE(WaitFor([&] { return injected() == 3u; }, 2000));
    c.Close(true);
}

}  // namespace
}  // namespace orbit
