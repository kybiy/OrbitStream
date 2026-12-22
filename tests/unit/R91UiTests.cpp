// R9.1 Stage 4: Host and Client pages without cut texts in every new state, controls that work, and the report lines.
#include <gtest/gtest.h>

#include "UiRig.h"
#include "client/ClientShell.h"
#include "core/Version.h"
#include "host/HostShell.h"

namespace orbit {
namespace {

using testing::Lang;
using testing::Rig;

TEST(R91Version, BuildLabel) { EXPECT_EQ(kBuildLabel, "R9.1"); }

host::HostModel Host() {
    host::HostModel m;
    m.phase = host::ServerPhase::Streaming;
    m.gameState = net::GameSessionState::Playing;
    m.clientName = L"PC-DA-SALA";
    m.gameTitle = L"Sample";
    m.inputAllowed = true;
    m.inputDiag.emplace();
    m.inputDiag->state = net::InputState::Active;
    m.inputDiag->received = 120;
    return m;
}

TEST(R91Ui, HostPagesFitInEveryInputState) {
    Lang keep;
    struct Case {
        const wchar_t* name;
        std::function<void(host::HostModel&)> apply;
    };
    const Case cases[] = {
        {L"active", [](host::HostModel&) {}},
        {L"idle", [](host::HostModel& m) { m = {}; }},
        {L"mouse", [](host::HostModel& m) { m.localMouseActive = true; m.localMousePauses = 12; m.inputDiag->state = net::InputState::SuspendedLocalActivity; }},
        {L"locked", [](host::HostModel& m) { m.inputLockedByHost = true; m.inputDiag->state = net::InputState::LockedByHost; }},
        {L"conflict", [](host::HostModel& m) { m.hotkeyConflict = m.extraHotkeyConflict = true; m.gamepadBackendReady = true; m.gamepadSlots = 3; }},
        {L"focus", [](host::HostModel& m) { m.hotkeyConflict = true; m.inputDiag->state = net::InputState::WaitingForFocus; }},
    };
    for (const auto lang : {Language::PortugueseBr, Language::English}) {
        SetCurrentLanguage(lang);
        for (const auto [w, h] : {std::pair{1280, 800}, std::pair{1920, 1080}}) {
            for (const auto& c : cases) {
                SCOPED_TRACE(platform::WideToUtf8(std::format(L"{} {} {}", c.name, w, lang == Language::English ? L"en" : L"pt")));
                auto m = Host();
                c.apply(m);
                client::ClientSettings appearance;
                HostConfig draft;
                host::HostShell shell(appearance, draft);
                const auto draw = [&](ui::Ui& u) { host::HostActions out; shell.Draw(u, m, out); };
                Rig rig(w, h);
                ASSERT_TRUE(rig.dc);
                rig.Frame(draw);
                rig.Frame(draw);
                EXPECT_EQ(rig.cut, "");
                if (lang == Language::PortugueseBr) rig.Save(std::format(L"r91_panel_{}_{}", c.name, w));
                shell.Navigate(host::HostPage::Settings);
                Rig tall(w, 6000);  // the whole scrolled page at the same width
                tall.Frame(draw);
                tall.Frame(draw);
                EXPECT_TRUE(tall.Has(lang == Language::English ? L"Automatic local mouse priority" : L"Prioridade automática do mouse local"));
                EXPECT_EQ(tall.cut, "");
                if (lang == Language::PortugueseBr) tall.Save(std::format(L"r91_settings_{}_{}", c.name, w));
            }
        }
    }
}

TEST(R91Ui, DesktopAndClipboardControlsAreGone) {
    Lang keep;
    SetCurrentLanguage(Language::PortugueseBr);
    Rig rig(1280, 6000);
    client::ClientSettings settings;
    client::ClientShell client(settings);
    client::ShellModel cm;
    const auto drawClient = [&](ui::Ui& u) { client::ShellActions out; client.Draw(u, cm, out); };
    for (const auto page : {client::Page::Home, client::Page::Library, client::Page::Settings}) {
        client.Navigate(page);
        rig.Frame(drawClient);
        rig.Frame(drawClient);
        for (const auto* gone : {L"Desktop", L"Área de Trabalho", L"Copiar e colar", L"Monitor do host"}) EXPECT_FALSE(rig.Has(gone)) << platform::WideToUtf8(gone);
    }
    client::ClientSettings appearance;
    HostConfig draft;
    host::HostShell shell(appearance, draft);
    shell.Navigate(host::HostPage::Settings);
    auto m = Host();
    const auto draw = [&](ui::Ui& u) { host::HostActions out; shell.Draw(u, m, out); };
    rig.Frame(draw);
    rig.Frame(draw);
    for (const auto* gone : {L"Permitir modo", L"Sincronizar", L"Saída de áudio"}) EXPECT_FALSE(rig.Has(gone)) << platform::WideToUtf8(gone);
    EXPECT_TRUE(rig.Has(L"Mutar som local do Host"));
}

TEST(R91Ui, ToggleAndReportsWork) {
    Lang keep;
    SetCurrentLanguage(Language::PortugueseBr);
    client::ClientSettings appearance;
    HostConfig draft;
    host::HostShell shell(appearance, draft);
    shell.Navigate(host::HostPage::Settings);
    auto m = Host();
    host::HostActions out;
    const auto draw = [&](ui::Ui& u) { out = {}; shell.Draw(u, m, out); };
    Rig rig(1280, 6000);
    rig.Frame(draw);
    rig.Frame(draw);
    ASSERT_TRUE(rig.Activate(draw, L"Prioridade automática do mouse local"));
    EXPECT_FALSE(draft.localMousePriority);
    EXPECT_TRUE(out.settingsChanged);

    auto text = host::HostNetworkSummary(m);
    EXPECT_NE(text.find(L"Host R9.1"), std::wstring::npos);
    EXPECT_NE(text.find(L"LocalMousePriority: ON active=false pauses=0"), std::wstring::npos);
    EXPECT_NE(text.find(L"EmergencyLock: OFF shortcut=Ctrl+Shift+F12"), std::wstring::npos);
    m.config.localMousePriority = false;
    m.localMousePauses = 4;
    m.inputLockedByHost = m.hotkeyConflict = true;
    text = host::HostNetworkSummary(m);
    EXPECT_NE(text.find(L"LocalMousePriority: OFF active=false pauses=4"), std::wstring::npos);
    EXPECT_NE(text.find(L"EmergencyLock: ON shortcut=in-use-by-another-app"), std::wstring::npos);
}

}  // namespace
}  // namespace orbit
