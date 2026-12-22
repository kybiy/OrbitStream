#include <gtest/gtest.h>

#include "input/InputInjector.h"
#include "input/InputPolicy.h"

using namespace orbit;
using input::Decision;
using input::InputInjector;
using input::InputPolicy;

namespace {
net::InputEventMsg Key(std::uint32_t vk, bool down) { return {1, vk, 0, 0, static_cast<std::uint8_t>(down)}; }
net::InputEventMsg Button(std::uint32_t b, bool down) { return {3, b, 0, 0, static_cast<std::uint8_t>(down)}; }
}  // namespace

TEST(InputPolicy, DisabledByDefault) {
    InputPolicy p;
    EXPECT_FALSE(p.Enabled());
    EXPECT_EQ(p.Decide(Key(0x41, true), 0), Decision::RejectDisabled);
    EXPECT_EQ(p.PressedCount(), 0u);
}

TEST(InputPolicy, DisconnectRevokesAndReleasesEverythingPressed) {
    InputPolicy p;
    p.EnableByLocalUser();
    EXPECT_EQ(p.Decide(Key(0x57, true), 1), Decision::Accept);   // W held
    EXPECT_EQ(p.Decide(Key(0x10, true), 2), Decision::Accept);   // Shift held
    EXPECT_EQ(p.Decide(Key(0x10, false), 3), Decision::Accept);  // Shift released
    EXPECT_EQ(p.Decide(Button(1, true), 4), Decision::Accept);   // left button held
    auto releases = p.OnDisconnect();
    ASSERT_EQ(releases.size(), 2u);
    for (const auto& r : releases) EXPECT_EQ(r.pressed, 0);
    EXPECT_FALSE(p.Enabled());
    EXPECT_EQ(p.Decide(Key(0x41, true), 5), Decision::RejectDisabled);  // must be re-authorised
}

TEST(InputPolicy, EmergencyStopLatchesUntilLocalReEnable) {
    InputPolicy p;
    p.EnableByLocalUser();
    EXPECT_EQ(p.Decide(Key(0x20, true), 1), Decision::Accept);
    EXPECT_EQ(p.EmergencyStop().size(), 1u);
    EXPECT_EQ(p.Decide(Key(0x20, true), 2), Decision::RejectEmergencyStop);
    p.EnableByLocalUser();
    EXPECT_EQ(p.Decide(Key(0x20, true), 3), Decision::Accept);
}

TEST(InputPolicy, MalformedEventsAreRejected) {
    InputPolicy p;
    p.EnableByLocalUser();
    EXPECT_EQ(p.Decide(Key(0, true), 0), Decision::RejectInvalid);
    EXPECT_EQ(p.Decide(Key(300, true), 0), Decision::RejectInvalid);
    EXPECT_EQ(p.Decide(Button(9, true), 0), Decision::RejectInvalid);
    EXPECT_EQ(p.Decide({2, 0, 100000, 0, 0}, 0), Decision::RejectInvalid);
    EXPECT_EQ(p.Decide({7, 1, 0, 0, 0}, 0), Decision::RejectInvalid);
    EXPECT_EQ(p.Decide({1, 0x41, 0, 0, 2}, 0), Decision::RejectInvalid);
}

TEST(InputPolicy, RateLimited) {
    InputPolicy p;
    p.EnableByLocalUser();
    int accepted = 0;
    for (int i = 0; i < 1500; ++i) accepted += p.Decide({2, 0, 1, 1, 0}, 10) == Decision::Accept;
    EXPECT_EQ(accepted, static_cast<int>(InputPolicy::kMaxEventsPerSecond));
    EXPECT_EQ(p.Decide({2, 0, 1, 1, 0}, 1'000'011), Decision::Accept);  // next window
}

TEST(InputPolicy, BlocksOsEscapeShortcuts) {
    InputPolicy p;
    p.EnableByLocalUser();
    EXPECT_EQ(p.Decide(Key(0x5B, true), 1), Decision::RejectForbiddenShortcut);  // LWIN
    EXPECT_EQ(p.Decide(Key(0x5C, true), 2), Decision::RejectForbiddenShortcut);  // RWIN
    EXPECT_EQ(p.Decide(Key(0x5D, true), 3), Decision::RejectForbiddenShortcut);  // APPS

    // Alt + Tab / Alt + F4 / Alt + Esc / Alt + Space
    EXPECT_EQ(p.Decide(Key(0x12, true), 4), Decision::Accept);
    EXPECT_EQ(p.Decide(Key(0x09, true), 5), Decision::RejectForbiddenShortcut);  // Alt+Tab
    EXPECT_EQ(p.Decide(Key(0x73, true), 6), Decision::RejectForbiddenShortcut);  // Alt+F4
    EXPECT_EQ(p.Decide(Key(0x1B, true), 7), Decision::RejectForbiddenShortcut);  // Alt+Esc
    EXPECT_EQ(p.Decide(Key(0x20, true), 8), Decision::RejectForbiddenShortcut);  // Alt+Space
    EXPECT_EQ(p.Decide(Key(0x12, false), 9), Decision::Accept);

    // Ctrl + Esc and Ctrl + Shift + Esc
    EXPECT_EQ(p.Decide(Key(0x11, true), 10), Decision::Accept);
    EXPECT_EQ(p.Decide(Key(0x1B, true), 11), Decision::RejectForbiddenShortcut);
    EXPECT_EQ(p.Decide(Key(0x10, true), 12), Decision::Accept);
    EXPECT_EQ(p.Decide(Key(0x1B, true), 13), Decision::RejectForbiddenShortcut);
}

TEST(InputPolicy, FocusLossSuspendsInputAndReleasesHeldKeys) {
    InputPolicy p;
    p.EnableByLocalUser();
    EXPECT_EQ(p.Decide(Key(0x57, true), 1), Decision::Accept);   // W held
    EXPECT_EQ(p.Decide(Button(1, true), 2), Decision::Accept);   // Left mouse held
    auto rel = p.SuspendFocusLoss();
    ASSERT_EQ(rel.size(), 2u);
    EXPECT_EQ(p.PressedCount(), 0u);
    EXPECT_TRUE(p.FocusSuspended());
    EXPECT_EQ(p.Decide(Key(0x41, true), 3), Decision::RejectFocusLost);
    p.ResumeFocus();
    EXPECT_EQ(p.Decide(Key(0x41, true), 4), Decision::Accept);
}

TEST(InputPolicy, InputInjectorRejectsWhenTargetWindowIsNotForeground) {
    InputInjector inj;
    inj.EnableByLocalUser();
    // No target window set -> foreground validation must reject without calling SendInput.
    EXPECT_EQ(inj.Deliver(Key(0x41, true), 1), Decision::RejectFocusLost);
    // Custom validator returning false (simulating unrelated app focused).
    HWND dummy = ::GetDesktopWindow();
    inj.SetActiveTarget(dummy, [](HWND) { return false; });
    EXPECT_EQ(inj.Deliver(Key(0x41, true), 2), Decision::RejectFocusLost);
    inj.DisableAndRelease();
}

// ---- R3: scan-code keys -------------------------------------------------------------------

#include "input/ClientInputMapping.h"

TEST(InputScanCodes, ClientBuildsLayoutIndependentScanEvents) {
    // 'W' key: scan 0x11. Right Ctrl: scan 0x1D + extended bit (lParam bit 24).
    auto w = orbit::input::MakeKeyEvent(true, 'W', (0x11u << 16) | 1u);
    ASSERT_TRUE(w.has_value());
    EXPECT_EQ(w->kind, orbit::net::kInputKeyScan);
    EXPECT_EQ(w->code, 0x11u);
    EXPECT_EQ(w->pressed, 1);
    auto rctrl = orbit::input::MakeKeyEvent(false, 0x11, (0x1Du << 16) | (1u << 24));
    ASSERT_TRUE(rctrl.has_value());
    EXPECT_EQ(rctrl->code, 0x1Du | orbit::net::kScanExtended);
    EXPECT_EQ(rctrl->pressed, 0);
    auto synthetic = orbit::input::MakeKeyEvent(true, 0x41, 0);  // no scan code -> VK fallback
    ASSERT_TRUE(synthetic.has_value());
    EXPECT_EQ(synthetic->kind, orbit::net::kInputKeyVk);
}

TEST(InputScanCodes, ClientTrackerReleasesEverythingItPressed) {
    orbit::input::HeldInputTracker t;
    t.OnSent({orbit::net::kInputKeyScan, 0x11, 0, 0, 1});
    t.OnSent({orbit::net::kInputKeyScan, 0x2A, 0, 0, 1});
    t.OnSent({orbit::net::kInputKeyScan, 0x2A, 0, 0, 0});
    t.OnSent({orbit::net::kInputMouseButton, 1, 0, 0, 1});
    t.OnSent({orbit::net::kInputKeyVk, 0x41, 0, 0, 1});
    EXPECT_EQ(t.Count(), 3u);
    const auto rel = t.ReleaseAll();
    EXPECT_EQ(rel.size(), 3u);
    for (const auto& r : rel) EXPECT_EQ(r.pressed, 0);
    EXPECT_EQ(t.Count(), 0u);
}

TEST(InputScanCodes, PolicyBlocksOsShortcutsSentAsScanCodesAndReleasesByKind) {
    orbit::input::InputPolicy p;
    p.EnableByLocalUser();
    using orbit::input::Decision;
    std::int64_t t = 1'000'000;
    const std::uint32_t ext = orbit::net::kScanExtended;
    EXPECT_EQ(p.Decide({5, 0x5B | ext, 0, 0, 1}, t), Decision::RejectForbiddenShortcut);  // LWin
    EXPECT_EQ(p.Decide({5, 0x38, 0, 0, 1}, t), Decision::Accept);                        // LAlt down
    EXPECT_EQ(p.Decide({5, 0x0F, 0, 0, 1}, t), Decision::RejectForbiddenShortcut);       // Alt+Tab
    EXPECT_EQ(p.Decide({5, 0x3E, 0, 0, 1}, t), Decision::RejectForbiddenShortcut);       // Alt+F4
    EXPECT_EQ(p.Decide({5, 0x1D | ext, 0, 0, 1}, t), Decision::Accept);                  // RCtrl
    EXPECT_EQ(p.Decide({5, 0x53 | ext, 0, 0, 1}, t), Decision::RejectForbiddenShortcut); // Ctrl+Alt+Del
    EXPECT_EQ(p.Decide({5, 0x11, 0, 0, 1}, t), Decision::Accept);                        // W while modifiers held
    EXPECT_EQ(p.Decide({5, 0x0, 0, 0, 1}, t), Decision::RejectInvalid);
    EXPECT_EQ(p.Decide({5, 0x2FF, 0, 0, 1}, t), Decision::RejectInvalid);
    const auto rel = p.SuspendFocusLoss();
    ASSERT_EQ(rel.size(), 3u);
    for (const auto& r : rel) {
        EXPECT_EQ(r.kind, 5);
        EXPECT_EQ(r.pressed, 0);
    }
}
