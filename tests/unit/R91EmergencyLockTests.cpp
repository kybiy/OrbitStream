// R9.1 Emergency Lock: one state for the menu button, the tray and Ctrl+Shift+F12, with or without a session. Offline: the
// registrar is a mock (no system-wide shortcut is taken from the user's desktop) and SendInput is replaced by a counter.
#include "LoopbackHarness.h"

#include <map>

#include "UiRig.h"
#include "host/EmergencyLock.h"
#include "host/HostShell.h"

namespace orbit {
namespace {

using namespace orbit::testing;
using host::EmergencyLock;

struct Keys {
    std::map<int, std::pair<UINT, UINT>> held;  // id -> modifiers, key
    std::set<std::pair<UINT, UINT>> taken;      // owned by "another program"
    int registrations = 0;
};
class MockRegistrar final : public host::IHotkeyRegistrar {
public:
    explicit MockRegistrar(Keys& k) : k_(k) {}
    bool Register(int id, UINT m, UINT vk) override {
        ++k_.registrations;
        return !k_.taken.contains({m, vk}) && k_.held.emplace(id, std::pair{m, vk}).second;
    }
    void Unregister(int id) override { EXPECT_EQ(k_.held.erase(id), 1u); }

private:
    Keys& k_;
};
constexpr std::pair<UINT, UINT> kMain{MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, VK_F12};
constexpr std::pair<UINT, UINT> kAltF12{MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_F12};
constexpr std::pair<UINT, UINT> kAltF11{MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_F11};

TEST(R91EmergencyLock, ShortcutIsRegisteredFromTheStartAndReleased) {
    Keys k;
    std::vector<bool> seen;
    {
        EmergencyLock lock([&](bool on) { seen.push_back(on); });
        EXPECT_FALSE(lock.OnHotkey(77));
        lock.Attach(std::make_unique<MockRegistrar>(k), HostConfig{}.emergencyLockShortcut);
        ASSERT_EQ(k.held.size(), 1u);  // a new installation: only Ctrl+Shift+F12
        EXPECT_EQ(k.held.at(EmergencyLock::kHotkeyMain), kMain);
        EXPECT_FALSE(lock.MainConflict() || lock.ExtraConflict());
        EXPECT_TRUE(lock.OnHotkey(EmergencyLock::kHotkeyMain));
        EXPECT_TRUE(lock.Locked());
        EXPECT_TRUE(lock.OnHotkey(EmergencyLock::kHotkeyMain));
        EXPECT_FALSE(lock.Locked());
        EXPECT_EQ(seen, (std::vector{true, false}));
        // Registered shortcuts arrive as WM_HOTKEY only: the focused key press must not toggle a second time.
        EXPECT_FALSE(lock.OnKeyDown(VK_F12, true, true, false, false));
        // Settings written by an earlier version keep their shortcut beside the new one.
        lock.SetExtraShortcut(0);
        EXPECT_EQ(k.held.at(EmergencyLock::kHotkeyExtra), kAltF12);
        lock.SetExtraShortcut(1);
        EXPECT_EQ(k.held.at(EmergencyLock::kHotkeyExtra), kAltF11);
        const int n = k.registrations;
        lock.SetExtraShortcut(1);
        EXPECT_EQ(k.registrations, n);
        lock.SetExtraShortcut(2);
        EXPECT_EQ(k.held.size(), 1u);
        lock.SetExtraShortcut(0);
    }
    EXPECT_TRUE(k.held.empty());
}

host::HostModel Menu(const EmergencyLock& lock) {  // what HostWindow::BuildModel does
    host::HostModel m;
    m.inputLockedByHost = lock.Locked();
    m.hotkeyConflict = lock.MainConflict();
    m.extraHotkeyConflict = lock.ExtraConflict();
    return m;
}

TEST(R91EmergencyLock, ConflictIsShownAndTheFocusedKeyAndButtonStillWork) {
    Lang keep;
    SetCurrentLanguage(Language::PortugueseBr);
    Keys k;
    k.taken = {kMain, kAltF11};
    EmergencyLock lock([](bool) {});
    lock.Attach(std::make_unique<MockRegistrar>(k), 1);
    EXPECT_TRUE(lock.MainConflict() && lock.ExtraConflict());
    EXPECT_TRUE(k.held.empty());
    EXPECT_FALSE(lock.OnKeyDown(VK_F12, true, false, false, false));
    EXPECT_FALSE(lock.OnKeyDown(VK_F12, true, true, true, false));
    EXPECT_FALSE(lock.OnKeyDown(VK_F11, true, true, false, false));
    EXPECT_TRUE(lock.OnKeyDown(VK_F12, true, true, false, false));
    EXPECT_TRUE(lock.Locked());
    EXPECT_TRUE(lock.OnKeyDown(VK_F12, true, true, false, true));  // key repeat
    EXPECT_TRUE(lock.Locked());
    EXPECT_TRUE(lock.OnKeyDown(VK_F11, true, false, true, false));
    EXPECT_FALSE(lock.Locked());

    client::ClientSettings appearance;
    HostConfig draft;
    host::HostShell shell(appearance, draft);
    host::HostActions out;
    const auto draw = [&](ui::Ui& u) { out = {}; shell.Draw(u, Menu(lock), out); };
    for (const auto [w, h] : {std::pair{1280, 800}, std::pair{1920, 1080}}) {
        Rig rig(w, h);
        ASSERT_TRUE(rig.dc);
        rig.Frame(draw);
        rig.Frame(draw);
        EXPECT_EQ(host::HotkeyConflictText(Menu(lock)), L"Atalho Ctrl+Shift+F12 em uso por outro app — use o botão abaixo");
        EXPECT_EQ(rig.cut, "");
        const auto buttonY = [&rig] {
            for (const auto& e : rig.ui.Elements()) if (e.name == L"Bloquear controle remoto") return e.rect.y;
            return -1.0f;
        };
        Rig plain(w, h);  // the notice takes its own line above the button
        const auto free = [&](ui::Ui& u) { host::HostActions o; shell.Draw(u, host::HostModel{}, o); };
        plain.Frame(free);
        plain.Frame(free);
        float freeY = -1;
        for (const auto& e : plain.ui.Elements()) if (e.name == L"Bloquear controle remoto") freeY = e.rect.y;
        EXPECT_GT(buttonY(), freeY + 10);
        EXPECT_GT(freeY, 0);
        rig.Save(std::format(L"r91_conflict_{}", w));
        ASSERT_TRUE(rig.Activate(draw, L"Bloquear controle remoto"));
        ASSERT_TRUE(out.lockInput.has_value());
        EXPECT_TRUE(*out.lockInput);
    }
    k.taken.clear();  // the other program closed: the next settings change takes the shortcut back
    lock.SetExtraShortcut(1);
    EXPECT_FALSE(lock.MainConflict() || lock.ExtraConflict());
}

TEST(R91EmergencyLock, LockedInTheIdleMenuBlocksTheSessionFromItsFirstEvent) {
    Lang keep;
    SetCurrentLanguage(Language::PortugueseBr);
    DataDirSandbox sandbox("r91-lock");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47937, [](HostConfig& c) { c.localMouseCooldownMs = 500; });
    h.closeDelay = 20ms;
    Keys k;
    EmergencyLock lock([&](bool on) { h.coord->SetHostInputLocked(on); });
    lock.Attach(std::make_unique<MockRegistrar>(k), 2);

    // Idle menu, no client: the shortcut flips the very button of the menu, both ways.
    client::ClientSettings appearance;
    HostConfig draft;
    host::HostShell shell(appearance, draft);
    const auto draw = [&](ui::Ui& u) { host::HostActions out; shell.Draw(u, Menu(lock), out); };
    Rig rig(1280, 800);
    ASSERT_TRUE(rig.dc);
    rig.Frame(draw);
    rig.Frame(draw);
    EXPECT_TRUE(rig.Has(L"Bloquear controle remoto"));
    EXPECT_FALSE(rig.Has(L"Liberar controle remoto"));
    ASSERT_TRUE(lock.OnHotkey(EmergencyLock::kHotkeyMain));
    rig.Frame(draw);
    rig.Frame(draw);  // Elements() are those of the frame before
    EXPECT_TRUE(rig.Has(L"Liberar controle remoto"));
    EXPECT_FALSE(rig.Has(L"Bloquear controle remoto"));
    rig.Save(L"r91_locked_idle");

    ASSERT_TRUE(h.server->Start().has_value());
    Peer c;
    std::mutex mu;
    net::InputDiagnosticsMsg diag;
    std::atomic<bool> everActive{false};
    c.onOther = [&](const net::Message& m) {
        if (m.header.type != net::MessageType::InputDiagnostics) return;
        if (auto d = net::DecodeInputDiagnostics(m.payload)) {
            if (d->state == net::InputState::Active) everActive = true;
            std::lock_guard g(mu);
            diag = *d;
        }
    };
    auto state = [&] { std::lock_guard g(mu); return diag; };
    ASSERT_TRUE(c.Connect(h, "r91-lock"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 3000));
    ASSERT_TRUE(c.Launch());
    ASSERT_TRUE(WaitFor([&] { return h.coord->SessionState() == net::GameSessionState::Playing; }, 3000));
    h.coord->SetInputTargetForTesting(reinterpret_cast<HWND>(static_cast<std::uintptr_t>(0x9192)), [](HWND) { return true; });
    ASSERT_TRUE(WaitFor([&] { return state().state == net::InputState::LockedByHost; }, 2000));
    auto send = [&] {
        net::InputEventMsg e{net::kInputMouseMove, 0, 3, 3, 0};
        e.generation = state().generation;
        return c.ch->Send(net::MessageType::InputEvent, net::Encode(e)).has_value();
    };
    ASSERT_TRUE(send());
    ASSERT_TRUE(WaitFor([&] { return h.coord->InputDiagnostics().rejectedLocked >= 1; }, 2000));
    EXPECT_EQ(h.coord->InputDiagnostics().injected, 0u);

    // The Host mouse is used meanwhile: the end of its cooldown never opens the lock.
    (void)h.coord->OnLocalMouseSample({reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(1)), 0, 0, RI_MOUSE_LEFT_BUTTON_DOWN, 0, 0}, NowUs());
    std::this_thread::sleep_for(800ms);
    EXPECT_TRUE(h.coord->IsHostInputLocked());
    EXPECT_EQ(h.coord->CurrentGamepadGate(), input::GamepadGate::Locked);
    ASSERT_TRUE(send());
    ASSERT_TRUE(WaitFor([&] { return h.coord->InputDiagnostics().rejectedLocked >= 2; }, 2000));
    EXPECT_EQ(h.coord->InputDiagnostics().injected, 0u);
    EXPECT_FALSE(everActive.load());

    // Released with the menu button; locked and released again with the shortcut during the session.
    lock.Set(false);
    ASSERT_TRUE(WaitFor([&] { return state().state == net::InputState::Active; }, 2000));
    ASSERT_TRUE(send());
    EXPECT_TRUE(WaitFor([&] { return h.coord->InputDiagnostics().injected == 1; }, 2000));
    ASSERT_TRUE(lock.OnHotkey(EmergencyLock::kHotkeyMain));
    ASSERT_TRUE(WaitFor([&] { return state().state == net::InputState::LockedByHost; }, 2000));
    ASSERT_TRUE(lock.OnHotkey(EmergencyLock::kHotkeyMain));
    ASSERT_TRUE(WaitFor([&] { return state().state == net::InputState::Active; }, 2000));
    ASSERT_TRUE(send());
    EXPECT_TRUE(WaitFor([&] { return h.coord->InputDiagnostics().injected == 2; }, 2000));
    c.Close(true);
}

TEST(R91EmergencyLock, TheRemoteSideCannotPressTheShortcut) {
    input::InputPolicy p;
    p.EnableByLocalUser();
    auto key = [](std::uint32_t vk) { return net::InputEventMsg{net::kInputKeyVk, vk, 0, 0, 1}; };
    ASSERT_EQ(p.Decide(key(VK_LCONTROL), 1), input::Decision::Accept);
    ASSERT_EQ(p.Decide(key(VK_LSHIFT), 2), input::Decision::Accept);
    EXPECT_EQ(p.Decide(key(VK_F12), 3), input::Decision::RejectForbiddenShortcut);
}

}  // namespace
}  // namespace orbit
