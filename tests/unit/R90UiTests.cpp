// R9.0 Stage 4: every new control fits at 1280x800 and 1920x1080 in both languages, works, and is in the reports.
// With ORBITSTREAM_SNAPSHOT_DIR set the pages are also written as PNG for a visual check.
#include "LoopbackHarness.h"

#include "UiRig.h"

#include "client/ClientShell.h"
#include "core/Locale.h"
#include "core/Version.h"
#include "host/HostShell.h"
#include "platform/Win32.h"
#include "ui/Ui.h"

namespace orbit {
namespace {

using testing::Lang;
using testing::Rig;

host::HostModel HostSample() {
    host::HostModel m;
    m.phase = host::ServerPhase::Streaming;
    m.gameState = net::GameSessionState::Playing;
    m.clientName = L"PC-DA-SALA";
    m.gameTitle = L"Sample";
    m.hostMute = audio::HostMuteState::Muted;
    m.update.current = "R9.0";
    m.update.available = "R9.1";
    m.update.configured = true;
    m.update.state = update::UpdateState::Available;
    return m;
}
client::ShellModel ClientSample() {
    client::ShellModel m;
    m.phase = client::ConnPhase::Connected;
    m.gameState = net::GameSessionState::Playing;
    m.hostName = L"PC-DO-HOST";
    m.streamVolume = 65;
    m.metrics.valid = true;
    m.metrics.transport = "UDP-GCM";
    m.codecName = L"HEVC";
    m.update.current = "R9.0";
    m.update.configured = true;
    return m;
}
// 1280x6000 and 1920x6000 show the whole scrolled page with the exact widths of 1280x800 and 1920x1080.
TEST(R90Ui, SettingsPagesFitInBothLanguages) {
    Lang keep;
    for (const auto lang : {Language::PortugueseBr, Language::English}) {
        SetCurrentLanguage(lang);
        for (const int w : {1280, 1920}) {
            SCOPED_TRACE(std::format("{} {}", w, lang == Language::English ? "en" : "pt"));
            Rig rig(w, 6000);
            ASSERT_TRUE(rig.dc);
            const std::wstring tag = std::format(L"{}_{}", w, lang == Language::English ? L"en" : L"pt");
            client::ClientSettings appearance;
            using US = update::UpdateState;
            using UE = update::UpdateError;
            for (const auto mute : {audio::HostMuteState::Off, audio::HostMuteState::Failed, audio::HostMuteState::Muted}) {
                auto hm = HostSample();
                hm.hostMute = mute;
                HostConfig draft;
                host::HostShell shell(appearance, draft);
                shell.Navigate(host::HostPage::Settings);
                const auto draw = [&](ui::Ui& u) { host::HostActions out; shell.Draw(u, hm, out); };
                rig.Frame(draw);
                rig.Frame(draw);
                EXPECT_TRUE(rig.Has(L"GitHub"));
                EXPECT_EQ(rig.cut, "");
                if (mute == audio::HostMuteState::Off) rig.Save(L"r90_host_settings_" + tag);
            }
            for (const auto [st, err] : {std::pair{US::Idle, UE::None}, {US::Checking, UE::None}, {US::UpToDate, UE::None}, {US::Available, UE::None},
                                         {US::Downloading, UE::None}, {US::Ready, UE::None}, {US::Failed, UE::Network}, {US::Failed, UE::NotConfigured},
                                         {US::Failed, UE::NoRelease}, {US::Failed, UE::BadFeed}, {US::Failed, UE::MissingAssets}, {US::Failed, UE::HashMismatch},
                                         {US::Failed, UE::UnsafePackage}, {US::Failed, UE::ExtractFailed}, {US::Failed, UE::NotWritable}, {US::Failed, UE::SwapFailed}}) {
                auto cm = ClientSample();
                cm.phase = client::ConnPhase::Idle;
                cm.gameState = net::GameSessionState::Disconnected;  // Playing would show the stream page instead
                cm.update.state = st;
                cm.update.error = err;
                cm.update.available = "R9.10.1";
                cm.update.progress = 0.42f;
                client::ClientSettings settings;
                client::ClientShell shell(settings);
                shell.Navigate(client::Page::Settings);
                const auto draw = [&](ui::Ui& u) { client::ShellActions out; shell.Draw(u, cm, out); };
                rig.Frame(draw);
                rig.Frame(draw);
                EXPECT_TRUE(rig.Has(L"GitHub"));  // the page is really there, down to its last section
                EXPECT_EQ(rig.cut, "") << static_cast<int>(st) << "/" << static_cast<int>(err);
                if (st == US::Downloading) rig.Save(L"r90_client_settings_" + tag);
            }
        }
    }
}

TEST(R90Ui, OverlayAndDiagnosticsFitAndWork) {
    Lang keep;
    SetCurrentLanguage(Language::PortugueseBr);
    for (const auto [w, h] : {std::pair{1280, 800}, std::pair{1920, 1080}}) {
        {
            SCOPED_TRACE(w);
            Rig rig(w, h);
            const auto cm = ClientSample();
            client::ClientSettings settings;
            client::ClientShell shell(settings);
            client::ShellActions out;
            const auto draw = [&](ui::Ui& u) { out = {}; shell.Draw(u, cm, out); };
            shell.Navigate(client::Page::Stream);
            rig.Frame(draw);
            shell.ToggleQuickOverlay();
            rig.Frame(draw);
            rig.Frame(draw);
            EXPECT_EQ(rig.cut, "");
            rig.Save(std::format(L"r90_overlay_{}", w));
            for (const auto* gone : {L"Monitor do host", L"Sincronizar", L"Desktop"}) EXPECT_FALSE(rig.Has(gone));
            ASSERT_TRUE(rig.Activate(draw, L"Áudio mudo"));
            EXPECT_TRUE(settings.muted);
            for (const auto& e : rig.ui.Elements()) {  // nothing outside the window
                if (e.visible.w > 0) EXPECT_LE(e.visible.y + e.visible.h, static_cast<float>(h) + 0.5f);
            }
        }
        Rig rig(w, 6000);
        client::ClientSettings settings;
        client::ClientShell shell(settings);
        const auto cm = ClientSample();
        const auto draw = [&](ui::Ui& u) { client::ShellActions out; shell.Draw(u, cm, out); };
        rig.Frame(draw);  // entering a session opens the stream page; Diagnostics is chosen after that
        shell.Navigate(client::Page::Diagnostics);
        rig.Frame(draw);
        rig.Frame(draw);
        rig.Save(std::format(L"r90_client_diag_{}", w));
        EXPECT_TRUE(rig.Has(L"Copiar resumo"));  // the page is really there

        for (const char* t : {"Modo da sess", "Origem do"}) EXPECT_EQ(rig.cut.find(t), std::string::npos) << rig.cut;
    }
}

TEST(R90Ui, ReportsCarryModeMonitorClipboardAndAudio) {
    Lang keep;
    SetCurrentLanguage(Language::PortugueseBr);
    auto text = client::ClientShell::BuildDiagnosticsText(ClientSample(), PresentationMode::NativeFit);
    EXPECT_NE(text.find(std::format(L"({})", platform::Utf8ToWide(kBuildLabel))), std::wstring::npos);
    EXPECT_NE(text.find(L"SessionMode: Game\n"), std::wstring::npos);
    EXPECT_NE(text.find(L"game process only"), std::wstring::npos);
    EXPECT_EQ(text.find(L"Clipboard"), std::wstring::npos);
    EXPECT_NE(text.find(L"volume=65%"), std::wstring::npos);
    text = host::HostNetworkSummary(HostSample());
    EXPECT_NE(text.find(L"Host " + platform::Utf8ToWide(kBuildLabel)), std::wstring::npos);
    EXPECT_NE(text.find(L"só o jogo · este PC está mudo"), std::wstring::npos);
}

TEST(R90Ui, UpdatePanelNeedsAClickAndNoActiveSession) {
    Lang keep;
    SetCurrentLanguage(Language::PortugueseBr);
    Rig rig(1280, 6000);
    client::ClientSettings settings;
    client::ClientShell shell(settings);
    client::ShellActions out;
    auto cm = ClientSample();
    cm.gameState = net::GameSessionState::GameSelection;
    cm.update.state = update::UpdateState::Available;
    cm.update.available = "R9.1";
    const auto draw = [&](ui::Ui& u) { out = {}; shell.Draw(u, cm, out); };
    shell.Navigate(client::Page::Settings);
    rig.Frame(draw);
    EXPECT_FALSE(out.update.install || out.update.check);
    (void)rig.Activate(draw, L"Atualizar e reiniciar");  // connected: disabled
    EXPECT_FALSE(out.update.install);
    cm.phase = client::ConnPhase::Idle;
    rig.Frame(draw);
    ASSERT_TRUE(rig.Activate(draw, L"Atualizar e reiniciar"));
    EXPECT_TRUE(out.update.install);
    ASSERT_TRUE(rig.Activate(draw, L"Verificar atualizações"));
    EXPECT_TRUE(out.update.check);
    ASSERT_TRUE(rig.Activate(draw, L"Verificar ao iniciar"));
    EXPECT_TRUE(settings.updateCheckOnStart);
    EXPECT_TRUE(out.settingsChanged);
}

}  // namespace
}  // namespace orbit
