// R4 regression tests: input delivery diagnostics, new protocol messages, client streaming
// limits, client settings/history persistence, hardware profile recommendation and a headless
// layout check of every Client page at the supported window sizes and DPI scales.
#include <gtest/gtest.h>

#include <windows.h>

#include "client/ClientSettings.h"
#include "client/ClientShell.h"
#include "core/Config.h"
#include "core/Locale.h"
#include "input/InputInjector.h"
#include "network/Protocol.h"
#include "platform/HardwareInfo.h"
#include "ui/Canvas.h"
#include "ui/Theme.h"
#include "ui/Ui.h"
#include "platform/Win32.h"
#include <unordered_map>

using namespace orbit;
using input::Decision;
using input::InputInjector;

namespace {
net::InputEventMsg KeyEv(std::uint32_t vk, bool down) { return {1, vk, 0, 0, static_cast<std::uint8_t>(down)}; }
HWND FakeGameWindow() { return reinterpret_cast<HWND>(static_cast<std::uintptr_t>(0x1234)); }
}  // namespace

// ---- input delivery and diagnostics -------------------------------------------------------

TEST(R4Input, CountsEveryDecisionAndInjectsOnlyWhenGameIsForeground) {
    InputInjector inj;
    std::vector<INPUT> sent;
    inj.SetSinkForTesting([&](const INPUT& in) { sent.push_back(in); return 1u; }, true);
    bool gameForeground = false;
    inj.SetActiveTarget(FakeGameWindow(), [&](HWND) { return gameForeground; });

    EXPECT_EQ(inj.Deliver(KeyEv(0x41, true), 1), Decision::RejectDisabled);  // host has not allowed input
    inj.EnableByLocalUser();
    EXPECT_EQ(inj.Deliver(KeyEv(0x41, true), 2), Decision::RejectFocusLost);  // e.g. the Client window in front
    EXPECT_TRUE(sent.empty());
    gameForeground = true;
    EXPECT_EQ(inj.Deliver(KeyEv(0x41, true), 3), Decision::Accept);
    EXPECT_EQ(inj.Deliver(KeyEv(0x41, false), 4), Decision::Accept);
    EXPECT_EQ(sent.size(), 2u);

    const auto c = inj.Counters();
    EXPECT_EQ(c.received, 4u);
    EXPECT_EQ(c.accepted, 2u);
    EXPECT_EQ(c.injected, 2u);
    EXPECT_EQ(c.injectFailures, 0u);
    EXPECT_EQ(c.rejectedDisabled, 1u);
    EXPECT_EQ(c.rejectedFocus, 1u);
    inj.ResetCounters();
    EXPECT_EQ(inj.Counters().received, 0u);
    inj.DisableAndRelease();
}

TEST(R4Input, StateExplainsWhyInputIsNotDelivered) {
    InputInjector inj;
    inj.SetSinkForTesting([](const INPUT&) { return 1u; }, true);
    EXPECT_EQ(inj.CurrentState(true, false), net::InputState::Disabled);
    inj.EnableByLocalUser();
    EXPECT_EQ(inj.CurrentState(false, false), net::InputState::WaitingForGame);
    bool fg = false;
    inj.SetActiveTarget(FakeGameWindow(), [&](HWND) { return fg; });
    EXPECT_EQ(inj.CurrentState(true, false), net::InputState::WaitingForFocus);
    EXPECT_EQ(inj.CurrentState(true, true), net::InputState::BlockedByWindows);  // elevated game (UIPI)
    fg = true;
    EXPECT_EQ(inj.CurrentState(true, false), net::InputState::Active);
    inj.EmergencyStop();
    EXPECT_EQ(inj.CurrentState(true, false), net::InputState::EmergencyStop);
}

TEST(R4Input, RefusedSendInputIsReportedAsBlockedByWindows) {
    InputInjector inj;
    inj.SetSinkForTesting([](const INPUT&) { return 0u; }, true);  // Windows inserted nothing
    inj.EnableByLocalUser();
    inj.SetActiveTarget(FakeGameWindow(), [](HWND) { return true; });
    EXPECT_EQ(inj.Deliver(KeyEv(0x41, true), 1), Decision::Accept);
    const auto c = inj.Counters();
    EXPECT_EQ(c.injected, 0u);
    EXPECT_GE(c.injectFailures, 1u);
    EXPECT_EQ(inj.CurrentState(true, false), net::InputState::BlockedByWindows);
    inj.DisableAndRelease();
}

// ---- protocol ---------------------------------------------------------------------------

TEST(R4Protocol, ClientPreferencesRoundTripAndValidation) {
    EXPECT_TRUE(net::IsKnownType(22));
    EXPECT_TRUE(net::IsKnownType(23));
    EXPECT_FALSE(net::IsKnownType(24));
    const net::ClientPreferencesMsg m{1280, 720, 30, 8000, 1};
    auto bytes = net::Encode(m);
    auto d = net::DecodeClientPreferences(bytes);
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(d->maxWidth, 1280);
    EXPECT_EQ(d->maxHeight, 720);
    EXPECT_EQ(d->maxFps, 30);
    EXPECT_EQ(d->maxBitrateKbps, 8000u);
    EXPECT_EQ(d->softwareDecode, 1);
    EXPECT_TRUE(net::DecodeClientPreferences(net::Encode(net::ClientPreferencesMsg{})).has_value());  // no limits

    auto trailing = bytes;
    trailing.push_back(0);
    EXPECT_FALSE(net::DecodeClientPreferences(trailing).has_value());
    EXPECT_FALSE(net::DecodeClientPreferences(std::span(bytes).first(bytes.size() - 1)).has_value());
    EXPECT_FALSE(net::DecodeClientPreferences(net::Encode(net::ClientPreferencesMsg{100, 720, 30, 8000, 0})).has_value());
    EXPECT_FALSE(net::DecodeClientPreferences(net::Encode(net::ClientPreferencesMsg{1280, 720, 1000, 8000, 0})).has_value());
    EXPECT_FALSE(net::DecodeClientPreferences(net::Encode(net::ClientPreferencesMsg{1280, 720, 30, 10, 0})).has_value());
    EXPECT_FALSE(net::DecodeClientPreferences(net::Encode(net::ClientPreferencesMsg{1280, 720, 30, 8000, 2})).has_value());
}

TEST(R4Protocol, InputDiagnosticsRoundTripCarriesNoKeyContents) {
    net::InputDiagnosticsMsg m;
    m.state = net::InputState::ClientForeground;
    m.received = 43;
    m.accepted = 20;
    m.injected = 20;
    m.rejectedFocus = 23;
    m.targetPid = 4242;
    m.targetElevated = 0;
    m.targetExe = "OrbitSampleGame.exe";
    auto bytes = net::Encode(m);
    auto d = net::DecodeInputDiagnostics(bytes);
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(d->state, net::InputState::ClientForeground);
    EXPECT_EQ(d->received, 43u);
    EXPECT_EQ(d->rejectedFocus, 23u);
    EXPECT_EQ(d->targetExe, "OrbitSampleGame.exe");
    bytes.push_back(1);
    EXPECT_FALSE(net::DecodeInputDiagnostics(bytes).has_value());
    EXPECT_FALSE(net::DecodeInputDiagnostics(std::span(bytes).first(5)).has_value());
    EXPECT_FALSE(std::string_view(net::ToString(net::InputState::BlockedByWindows)).empty());
}

// ---- client streaming limits ------------------------------------------------------------

TEST(R4Video, ClientLimitsOnlyLowerTheHostConfiguration) {
    VideoConfig host;
    host.width = 2560;
    host.height = 1440;
    host.fps = 120;
    host.bitrateKbps = 40000;
    auto v = LimitVideoConfig(host, 1920, 1080, 60, 20000);
    EXPECT_EQ(v.width, 1920u);
    EXPECT_EQ(v.height, 1080u);
    EXPECT_EQ(v.fps, 60u);
    EXPECT_EQ(v.bitrateKbps, 20000u);

    auto same = LimitVideoConfig(host, 0, 0, 0, 0);
    EXPECT_EQ(same.width, 2560u);
    EXPECT_EQ(same.fps, 120u);
    auto higher = LimitVideoConfig(host, 3840, 2160, 240, 90000);  // never raises
    EXPECT_EQ(higher.width, 2560u);
    EXPECT_EQ(higher.height, 1440u);
    EXPECT_EQ(higher.fps, 120u);
    EXPECT_EQ(higher.bitrateKbps, 40000u);

    VideoConfig fhd;  // 1920x1080: a 4:3 limit keeps 16:9 and even sizes
    auto a = LimitVideoConfig(fhd, 1280, 1024, 0, 0);
    EXPECT_EQ(a.width, 1280u);
    EXPECT_EQ(a.height, 720u);
    auto odd = LimitVideoConfig(fhd, 1001, 0, 0, 0);
    EXPECT_EQ(odd.width % 2, 0u);
    EXPECT_EQ(odd.height % 2, 0u);
    EXPECT_LE(odd.width, 1001u);
}

// ---- client settings and history ---------------------------------------------------------

TEST(R4Settings, RoundTripAndToleratesDamagedFiles) {
    client::ClientSettings s;
    s.language = Language::English;
    s.theme = client::ThemeChoice::Light;
    s.accent = 3;
    s.reducedMotion = true;
    s.profile = client::ProfileChoice::Custom;
    s.customWidth = 1600;
    s.customHeight = 900;
    s.customFps = 30;
    s.customBitrateKbps = 12000;
    s.decoder = client::DecoderChoice::Software;
    s.overlayShortcut = client::OverlayShortcut::F1;
    s.volumePercent = 35;
    s.muted = true;
    EXPECT_EQ(client::ParseSettings(client::SerializeSettings(s)), s);

    const auto damaged = client::ParseSettings("theme = purple\nvolume = 900\n\x01\x02garbage\nunknown_key = 1\naccent = 2\n");
    EXPECT_EQ(damaged.theme, client::ThemeChoice::Dark);  // invalid values keep defaults
    EXPECT_EQ(damaged.volumePercent, client::ClientSettings{}.volumePercent);
    EXPECT_EQ(damaged.accent, 2);
}

TEST(R4Settings, HistoryKeepsRecentGamesPerComputerAndForgets) {
    client::ClientHistory h;
    h.MarkConnected("192.168.1.20", 47900, 1700000000);
    for (int i = 0; i < 12; ++i) h.MarkPlayed("192.168.1.20", 47900, "game-" + std::to_string(i));
    h.MarkPlayed("192.168.1.20", 47900, "game-5");
    const auto* e = h.Find("192.168.1.20", 47900);
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->lastConnectedUnix, 1700000000);
    ASSERT_EQ(e->recentGames.size(), 8u);
    EXPECT_EQ(e->recentGames.front(), "game-5");

    const auto parsed = client::ParseHistory(client::SerializeHistory(h));
    ASSERT_NE(parsed.Find("192.168.1.20", 47900), nullptr);
    EXPECT_EQ(parsed.Find("192.168.1.20", 47900)->recentGames, e->recentGames);

    EXPECT_EQ(client::ParseHistory("bad line\n|||\n10.0.0.1|99999|1|x\n").Find("10.0.0.1", 0), nullptr);
    h.Forget("192.168.1.20", 47900);
    EXPECT_EQ(h.Find("192.168.1.20", 47900), nullptr);
}

TEST(R4Settings, AtomicWriteNeverTouchesRealAppData) {
    wchar_t tmp[MAX_PATH]{};
    ASSERT_GT(::GetTempPathW(MAX_PATH, tmp), 0u);
    const auto file = std::filesystem::path(tmp) / L"orbit_r4_settings_test.conf";
    client::ClientSettings s;
    s.volumePercent = 42;
    ASSERT_TRUE(client::SaveClientSettings(file, s).has_value());
    EXPECT_EQ(client::LoadClientSettings(file).volumePercent, 42);
    std::filesystem::remove(file);
    EXPECT_EQ(client::LoadClientSettings(file), client::ClientSettings{});  // missing file -> defaults
}

// ---- old hardware profile -----------------------------------------------------------------

TEST(R4Hardware, RecommendationMatchesDecoderCapabilities) {
    platform::GpuCapabilities good;
    good.featureLevel = D3D_FEATURE_LEVEL_11_1;
    good.videoDevice = good.h264DecodeProfile = good.h264Decode1080p = good.nv12Texture = true;
    auto r = platform::RecommendProfile(good, 1920, 1080, 8);
    EXPECT_EQ(r.profile, platform::StreamProfile::Balanced);
    EXPECT_EQ(r.height, 1080u);
    EXPECT_FALSE(r.softwareDecode);

    auto warp = good;
    warp.warp = true;
    r = platform::RecommendProfile(warp, 1920, 1080, 4);
    EXPECT_EQ(r.profile, platform::StreamProfile::Compatibility);
    EXPECT_TRUE(r.softwareDecode);
    EXPECT_EQ(r.height, 720u);
    EXPECT_EQ(r.fps, 30u);

    auto no1080 = good;  // e.g. an old iGPU without a 1080p DXVA H.264 configuration
    no1080.h264Decode1080p = false;
    r = platform::RecommendProfile(no1080, 1920, 1080, 4);
    EXPECT_EQ(r.profile, platform::StreamProfile::Compatibility);
    EXPECT_TRUE(r.softwareDecode);

    auto fl10 = good;
    fl10.featureLevel = D3D_FEATURE_LEVEL_10_0;
    r = platform::RecommendProfile(fl10, 1920, 1080, 4);
    EXPECT_EQ(r.height, 720u);
    EXPECT_FALSE(r.softwareDecode);

    r = platform::RecommendProfile(good, 1366, 768, 4);  // small monitor
    EXPECT_EQ(r.height, 720u);
}

// ---- headless layout: every page, sizes 1024x768..2560x1440, 100..200 %, PT and EN -------------

namespace {

client::ShellModel SampleModel(bool connected) {
    client::ShellModel m;
    m.gpu.adapterName = "Test GPU";
    m.gpu.featureLevel = D3D_FEATURE_LEVEL_11_0;
    m.recommendation.reason = "test";
    m.osVersion = L"Windows 11 Pro 24H2 (build 26100)";
    m.cpuName = L"Intel(R) Core(TM) i5-3570 CPU @ 3.40GHz";
    m.displayW = 1920;
    m.displayH = 1080;
    for (int i = 0; i < 3; ++i) {
        client::HostView h;
        h.address = "192.168.0." + std::to_string(10 + i);
        h.port = 47900;
        h.name = L"Computador da sala com um nome bem comprido " + std::to_wstring(i);
        h.paired = i != 1;
        h.fingerprintHex = std::string(64, 'A');
        m.hosts.push_back(h);
    }
    if (connected) {
        m.phase = client::ConnPhase::Connected;
        m.hostAddress = "192.168.0.10";
        m.port = 47900;
        m.gameState = net::GameSessionState::GameSelection;
        for (int i = 0; i < 23; ++i) {
            client::GameView g;
            g.id = "game-" + std::to_string(i);
            g.title = i % 4 == 0 ? L"A Very Long Game Title That Must Be Ellipsized Somewhere " + std::to_wstring(i)
                                 : L"Game " + std::to_wstring(i);
            g.recentRank = i < 3 ? i : -1;
            m.games.push_back(g);
        }
    }
    return m;
}

struct LayoutCase {
    int pxW, pxH;
    float scale;
};

}  // namespace

TEST(R4Layout, EveryClientPageFitsAllSizesAndScales) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    const LayoutCase cases[] = {{1024, 768, 1.0f},   {1280, 800, 1.25f},  {1366, 768, 1.0f},  {1920, 1080, 1.0f},
                                {1920, 1080, 1.5f},  {2560, 1440, 1.0f},  {2560, 1440, 2.0f}, {1024, 768, 1.25f},
                                {2560, 1440, 1.5f},  {1920, 1080, 2.0f}};
    const client::Page pages[] = {client::Page::Home, client::Page::Library, client::Page::Computers,
                                  client::Page::Settings, client::Page::Diagnostics, client::Page::Stream};
    const Language prevLang = CurrentLanguage();
    for (Language lang : {Language::English, Language::PortugueseBr}) {
        SetCurrentLanguage(lang);
        for (bool connected : {false, true}) {
            const auto model = SampleModel(connected);
            for (const auto& lc : cases) {
                for (client::Page page : pages) {
                    client::ClientSettings settings;
                    client::ClientShell shell(settings);
                    ui::Ui ui(canvas);
                    shell.Navigate(page);
                    const ui::Size vp{lc.pxW / lc.scale, lc.pxH / lc.scale};
                    // Two frames: the second one lays out with the first frame's measurements.
                    for (int f = 0; f < 2; ++f) {
                        client::ShellActions out;
                        canvas.Begin(nullptr);
                        ui.BeginFrame({vp, ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Teal), 1'000'000 * (f + 1), true}, {});
                        shell.Draw(ui, model, out);
                        ui.EndFrame();
                        canvas.End();
                    }
                    const auto& els = ui.Elements();
                    ASSERT_FALSE(els.empty());
                    int focusable = 0;
                    for (const auto& e : els) {
                        SCOPED_TRACE(std::format("lang={} connected={} {}x{}@{} page={}", static_cast<int>(lang), connected, lc.pxW,
                                                 lc.pxH, lc.scale, static_cast<int>(page)));
                        if (e.visible.w <= 0 || e.visible.h <= 0) continue;  // scrolled out of view
                        constexpr float kTol = 0.75f;
                        EXPECT_GE(e.visible.x, -kTol);
                        EXPECT_GE(e.visible.y, -kTol);
                        EXPECT_LE(e.visible.x + e.visible.w, vp.w + kTol);
                        EXPECT_LE(e.visible.y + e.visible.h, vp.h + kTol);
                        if (e.focusable && !e.blocker && !e.scrollArea) {
                            ++focusable;
                            EXPECT_FALSE(e.name.empty()) << "interactive element without an accessible name";
                        }
                    }
                    EXPECT_GT(focusable, 0);
                }
            }
        }
    }
    SetCurrentLanguage(prevLang);
}

// ---- host: LAN address choice, Steam import helpers, Host UI layout ----------------------------

#include "host/HostShell.h"
#include "host/LanAddresses.h"
#include "host/SteamLocator.h"

TEST(R4Lan, AdaptersAreClassifiedAndPhysicalHomeNetworkComesFirst) {
    using host::AdapterKind;
    EXPECT_EQ(host::ClassifyAdapter(L"Intel(R) Ethernet Controller I225-V", L"Ethernet", 6), AdapterKind::Ethernet);
    EXPECT_EQ(host::ClassifyAdapter(L"Intel(R) Wi-Fi 6 AX201", L"Wi-Fi", 71), AdapterKind::WiFi);
    EXPECT_EQ(host::ClassifyAdapter(L"WireGuard Tunnel", L"wg0", 53), AdapterKind::Vpn);
    EXPECT_EQ(host::ClassifyAdapter(L"Tailscale Tunnel", L"Tailscale", 53), AdapterKind::Vpn);
    EXPECT_EQ(host::ClassifyAdapter(L"Hyper-V Virtual Ethernet Adapter", L"vEthernet (WSL)", 6), AdapterKind::Virtual);
    EXPECT_EQ(host::ClassifyAdapter(L"Something", L"X", 131), AdapterKind::Vpn);

    EXPECT_TRUE(host::IsPrivateIPv4("192.168.0.10"));
    EXPECT_TRUE(host::IsPrivateIPv4("10.1.2.3"));
    EXPECT_TRUE(host::IsPrivateIPv4("172.20.0.1"));
    EXPECT_FALSE(host::IsPrivateIPv4("172.32.0.1"));
    EXPECT_FALSE(host::IsPrivateIPv4("8.8.8.8"));
    EXPECT_FALSE(host::IsPrivateIPv4("192.168.1"));
    EXPECT_FALSE(host::IsPrivateIPv4("192.168.1.300"));

    std::vector<host::LanAddress> list = {
        {"100.101.1.2", L"Tailscale", L"Tailscale Tunnel", AdapterKind::Vpn, false},
        {"172.27.0.1", L"vEthernet (WSL)", L"Hyper-V", AdapterKind::Virtual, false},
        {"192.168.0.50", L"Wi-Fi", L"Wi-Fi", AdapterKind::WiFi, true},
        {"192.168.0.40", L"Ethernet", L"Ethernet", AdapterKind::Ethernet, true},
    };
    host::SortLanAddresses(list);
    EXPECT_EQ(list[0].address, "192.168.0.40");
    EXPECT_EQ(list[1].address, "192.168.0.50");
    EXPECT_EQ(list.back().kind, AdapterKind::Virtual);
}

TEST(R4Steam, LibraryFoldersAndHelperExecutables) {
    const auto libs = host::ParseSteamLibraryFolders(
        "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"C:\\\\Program Files (x86)\\\\Steam\"\n\t}\n"
        "\t\"1\"\n\t{\n\t\t\"path\"\t\t\"D:\\\\SteamLibrary\"\n\t\t\"apps\" { \"1\" \"2\" }\n\t}\n}\n");
    ASSERT_EQ(libs.size(), 2u);
    EXPECT_EQ(libs[0].wstring(), L"C:\\Program Files (x86)\\Steam");
    EXPECT_EQ(libs[1].wstring(), L"D:\\SteamLibrary");
    EXPECT_TRUE(host::ParseSteamLibraryFolders("garbage \"path\" without value").empty());

    EXPECT_TRUE(host::IsHelperExecutableName(L"UnityCrashHandler64.exe"));
    EXPECT_TRUE(host::IsHelperExecutableName(L"vc_redist.x64.exe"));
    EXPECT_TRUE(host::IsHelperExecutableName(L"EasyAntiCheat_EOS_Setup.exe"));
    EXPECT_TRUE(host::IsHelperExecutableName(L"unins000.exe"));
    EXPECT_FALSE(host::IsHelperExecutableName(L"PEAK.exe"));
    EXPECT_FALSE(host::IsHelperExecutableName(L"MuseDash.exe"));
}

TEST(R4Layout, EveryHostPageFitsAllSizesAndScales) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    const LayoutCase cases[] = {{1024, 768, 1.0f}, {1280, 800, 1.25f}, {1366, 768, 1.0f}, {1920, 1080, 1.5f},
                                {2560, 1440, 1.0f}, {2560, 1440, 2.0f}, {1024, 768, 1.25f}, {1920, 1080, 2.0f}};
    host::HostModel m;
    m.gpuName = L"Test GPU";
    m.fingerprintHex = std::string(64, 'B');
    m.displays = {{L"Display 1", 1920, 1080}};
    for (int i = 0; i < 6; ++i) {
        host::HostGameView g;
        g.id = "g" + std::to_string(i);
        g.title = i == 2 ? L"Um jogo com um título realmente muito comprido para caber na linha" : L"Game " + std::to_wstring(i);
        g.enabled = i != 3;
        g.steamAppId = i == 1 ? 3527290 : 0;
        g.exeMissing = i == 4;
        g.exeName = L"Game.exe";
        m.games.push_back(g);
        host::HostDeviceView d;
        d.id = "d" + std::to_string(i);
        d.label = L"Computador da sala " + std::to_wstring(i);
        d.revoked = i == 2;
        m.devices.push_back(d);
    }
    m.lanAddresses = {{"192.168.0.40", L"Ethernet", L"Ethernet", host::AdapterKind::Ethernet, true},
                      {"100.101.1.2", L"Tailscale", L"Tailscale", host::AdapterKind::Vpn, false}};
    const Language prevLang = CurrentLanguage();
    for (Language lang : {Language::English, Language::PortugueseBr}) {
        SetCurrentLanguage(lang);
        for (int running = 0; running < 2; ++running) {
            m.phase = running ? host::ServerPhase::Streaming : host::ServerPhase::Stopped;
            m.config.allowLan = running == 1;
            m.inputAllowed = running == 1;
            m.gameState = running ? net::GameSessionState::Playing : net::GameSessionState::Disconnected;
            m.gameTitle = L"Game 1";
            m.clientName = L"Living room PC";
            m.code = "ABCD-EFGH-JKLM";
            m.codeSecondsLeft = running ? 321 : -1;
            for (const auto& lc : cases) {
                for (int page = 0; page < 4; ++page) {
                    client::ClientSettings appearance;
                    HostConfig draft;
                    host::HostShell shell(appearance, draft);
                    ui::Ui ui(canvas);
                    shell.Navigate(static_cast<host::HostPage>(page));
                    const ui::Size vp{lc.pxW / lc.scale, lc.pxH / lc.scale};
                    for (int f = 0; f < 2; ++f) {
                        host::HostActions out;
                        canvas.Begin(nullptr);
                        ui.BeginFrame({vp, ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Blue), 1'000'000 * (f + 1), true}, {});
                        shell.Draw(ui, m, out);
                        ui.EndFrame();
                        canvas.End();
                    }
                    int focusable = 0;
                    for (const auto& e : ui.Elements()) {
                        SCOPED_TRACE(std::format("host lang={} running={} {}x{}@{} page={}", static_cast<int>(lang), running, lc.pxW, lc.pxH,
                                                 lc.scale, page));
                        if (e.visible.w <= 0 || e.visible.h <= 0) continue;
                        constexpr float kTol = 0.75f;
                        EXPECT_GE(e.visible.x, -kTol);
                        EXPECT_GE(e.visible.y, -kTol);
                        EXPECT_LE(e.visible.x + e.visible.w, vp.w + kTol);
                        EXPECT_LE(e.visible.y + e.visible.h, vp.h + kTol);
                        if (e.focusable && !e.blocker && !e.scrollArea) {
                            ++focusable;
                            EXPECT_FALSE(e.name.empty()) << "interactive element without an accessible name";
                        }
                    }
                    EXPECT_GT(focusable, 0);
                }
            }
        }
    }
    SetCurrentLanguage(prevLang);
}

// ---- R4.1: every visible control receives clicks inside its own bounds -------------------------

namespace {

struct ClickAuditResult {
    int checked = 0;
    std::vector<std::string> failures;
};

// `draw(ui, frameIndex, events)` draws one frame of a freshly built shell and returns false when
// the shell could not be built. For each interactive element of the settled layout: the topmost
// element at its centre and near each edge must be itself, ids must be unique, and a real
// down/up sequence at the centre must resolve to that element.
template <class MakeAndDraw>
ClickAuditResult AuditClicks(ui::Canvas& canvas, ui::Size vp, MakeAndDraw makeAndDraw, const std::string& where) {
    ClickAuditResult res;
    std::vector<ui::Element> settled;
    makeAndDraw(canvas, vp, std::vector<ui::InputEvent>{}, &settled, nullptr);
    std::unordered_map<std::uint64_t, int> seen;
    for (const auto& e : settled) {
        if (++seen[e.id] == 2) res.failures.push_back(std::format("{}: duplicate id for '{}'", where, platform::WideToUtf8(e.name)));
    }
    for (const auto& e : settled) {
        if (!e.focusable || e.blocker || e.scrollArea || e.disabled) continue;
        if (e.visible.w < 6 || e.visible.h < 6) continue;
        const ui::Rect v = e.visible;
        const ui::Point pts[] = {v.Center(), {v.x + 2, v.y + v.h / 2}, {v.x + v.w - 2, v.y + v.h / 2},
                                 {v.x + v.w / 2, v.y + 2}, {v.x + v.w / 2, v.y + v.h - 2}};
        for (const auto& p : pts) {
            std::uint64_t top = 0;
            for (auto it = settled.rbegin(); it != settled.rend(); ++it) {
                if (it->visible.w <= 0 || it->visible.h <= 0 || !it->visible.Contains(p) || it->scrollArea) continue;
                top = it->id;
                break;
            }
            if (top != e.id) {
                std::string other = "nothing";
                for (const auto& o : settled)
                    if (o.id == top) other = platform::WideToUtf8(o.name);
                res.failures.push_back(std::format("{}: point ({:.0f},{:.0f}) inside '{}' hits '{}'", where, p.x, p.y,
                                                   platform::WideToUtf8(e.name), other));
                break;
            }
        }
        std::vector<ui::InputEvent> click(3);
        click[0].type = ui::InputEvent::Type::MouseMove;
        click[1].type = ui::InputEvent::Type::MouseDown;
        click[2].type = ui::InputEvent::Type::MouseUp;
        for (auto& c : click) {
            c.x = v.Center().x;
            c.y = v.Center().y;
        }
        std::uint64_t clicked = 0;
        makeAndDraw(canvas, vp, click, nullptr, &clicked);
        if (clicked != e.id) {
            res.failures.push_back(std::format("{}: click on '{}' resolved to another element", where, platform::WideToUtf8(e.name)));
        }
        ++res.checked;
    }
    return res;
}

}  // namespace

TEST(R41Clicks, EveryClientControlReceivesItsOwnClicks) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    const LayoutCase cases[] = {{1280, 720, 1.0f}, {1366, 768, 1.25f}, {1920, 1080, 1.75f}, {2560, 1440, 2.0f}};
    const client::Page pages[] = {client::Page::Home, client::Page::Library, client::Page::Computers,
                                  client::Page::Settings, client::Page::Diagnostics, client::Page::Stream};
    int checked = 0;
    for (bool connected : {false, true}) {
        const auto model = SampleModel(connected);
        for (const auto& lc : cases) {
            for (client::Page page : pages) {
                auto draw = [&](ui::Canvas& cv, ui::Size vp, const std::vector<ui::InputEvent>& ev, std::vector<ui::Element>* els,
                                std::uint64_t* clicked) {
                    client::ClientSettings settings;
                    client::ClientShell shell(settings);
                    ui::Ui ui(cv);
                    shell.Navigate(page);
                    for (int f = 0; f < 3; ++f) {
                        client::ShellActions out;
                        cv.Begin(nullptr);
                        ui.BeginFrame({vp, ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Teal), 1'000'000 * (f + 1), true},
                                      f == 2 ? std::span<const ui::InputEvent>(ev) : std::span<const ui::InputEvent>{});
                        shell.Draw(ui, model, out);
                        if (f == 2 && clicked) *clicked = ui.ClickedId();
                        ui.EndFrame();
                        cv.End();
                    }
                    if (els) *els = ui.Elements();
                };
                const ui::Size vp{lc.pxW / lc.scale, lc.pxH / lc.scale};
                const auto r = AuditClicks(canvas, vp, draw,
                                           std::format("client {}x{}@{} page={} connected={}", lc.pxW, lc.pxH, lc.scale,
                                                       static_cast<int>(page), connected));
                checked += r.checked;
                for (const auto& f : r.failures) ADD_FAILURE() << f;
            }
        }
    }
    EXPECT_GT(checked, 200);
}

TEST(R41Clicks, EveryHostControlReceivesItsOwnClicks) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    const LayoutCase cases[] = {{1280, 720, 1.0f}, {1366, 768, 1.25f}, {1920, 1080, 1.75f}, {2560, 1440, 2.0f}};
    host::HostModel m;
    m.gpuName = L"Test GPU";
    m.fingerprintHex = std::string(64, 'B');
    m.displays = {{L"Display 1", 1920, 1080}};
    for (int i = 0; i < 4; ++i) {
        host::HostGameView g;
        g.id = "g" + std::to_string(i);
        g.title = L"Game " + std::to_wstring(i);
        g.enabled = i != 1;
        g.exeName = L"Game.exe";
        m.games.push_back(g);
        host::HostDeviceView d;
        d.id = "d" + std::to_string(i);
        d.label = L"PC " + std::to_wstring(i);
        d.revoked = i == 2;
        m.devices.push_back(d);
    }
    m.lanAddresses = {{"192.168.0.40", L"Ethernet", L"Ethernet", host::AdapterKind::Ethernet, true},
                      {"100.101.1.2", L"Tailscale", L"Tailscale", host::AdapterKind::Vpn, false}};
    int checked = 0;
    for (int running = 0; running < 2; ++running) {
        m.phase = running ? host::ServerPhase::Streaming : host::ServerPhase::Stopped;
        m.config.allowLan = running == 1;
        m.inputAllowed = running == 1;
        m.gameState = running ? net::GameSessionState::Playing : net::GameSessionState::Disconnected;
        m.code = "ABCD-EFGH-JKLM";
        m.codeSecondsLeft = running ? 321 : -1;
        m.invitation = "orbit://192.168.0.40:47900/pair?fp=" + std::string(64, 'B');
        for (const auto& lc : cases) {
            for (int page = 0; page < 4; ++page) {
                auto draw = [&](ui::Canvas& cv, ui::Size vp, const std::vector<ui::InputEvent>& ev, std::vector<ui::Element>* els,
                                std::uint64_t* clicked) {
                    client::ClientSettings appearance;
                    HostConfig draft;
                    host::HostShell shell(appearance, draft);
                    ui::Ui ui(cv);
                    shell.Navigate(static_cast<host::HostPage>(page));
                    for (int f = 0; f < 3; ++f) {
                        host::HostActions out;
                        cv.Begin(nullptr);
                        ui.BeginFrame({vp, ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Blue), 1'000'000 * (f + 1), true},
                                      f == 2 ? std::span<const ui::InputEvent>(ev) : std::span<const ui::InputEvent>{});
                        shell.Draw(ui, m, out);
                        if (f == 2 && clicked) *clicked = ui.ClickedId();
                        ui.EndFrame();
                        cv.End();
                    }
                    if (els) *els = ui.Elements();
                };
                const ui::Size vp{lc.pxW / lc.scale, lc.pxH / lc.scale};
                const auto r = AuditClicks(canvas, vp, draw,
                                           std::format("host {}x{}@{} page={} running={}", lc.pxW, lc.pxH, lc.scale, page, running));
                checked += r.checked;
                for (const auto& f : r.failures) ADD_FAILURE() << f;
            }
        }
    }
    EXPECT_GT(checked, 200);
}

TEST(R41Clicks, NumericIdsNeverCollide) {
    ui::Canvas canvas;
    ui::Ui ui(canvas);
    std::unordered_map<std::uint64_t, int> seen;
    for (std::uint64_t outer = 0; outer < 8; ++outer) {
        ui.PushId(outer);
        for (std::uint64_t v = 0; v < 512; ++v) {
            ui.PushId(v);
            EXPECT_EQ(++seen[ui.Id("nav")], 1) << "collision at " << outer << "/" << v;
            ui.PopId();
        }
        ui.PopId();
    }
}

// ---- R4.1: offscreen renders of the real UI code (no window, no GPU, no input) ----------------
// Runs only when ORBITSTREAM_SNAPSHOT_DIR names a folder; writes PNGs there. Direct2D draws into a
// WIC (CPU) bitmap, so this never touches the desktop. Sample data only.

#include <d2d1_1.h>
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")

namespace {

template <class DrawFn>
bool RenderPng(ui::Canvas& canvas, int pxW, int pxH, float scale, const ui::Palette& pal, DrawFn draw, const std::wstring& path) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
    ComPtr<IWICBitmap> bmp;
    if (FAILED(wic->CreateBitmap(pxW, pxH, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return false;
    ComPtr<ID2D1Factory1> f;
    if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, f.GetAddressOf()))) return false;
    const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                                    96.0f * scale, 96.0f * scale);
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(f->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return false;
    ComPtr<ID2D1DeviceContext> dc;
    if (FAILED(rt.As(&dc))) return false;
    ui::Ui ui(canvas);
    const ui::Size vp{pxW / scale, pxH / scale};
    for (int frame = 0; frame < 3; ++frame) {
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(pal.bg.r, pal.bg.g, pal.bg.b, 1.0f));
        canvas.Begin(dc.Get());
        ui.BeginFrame({vp, pal, 1'000'000 * (frame + 1), true}, {});
        draw(ui);
        ui.EndFrame();
        canvas.End();
        if (FAILED(dc->EndDraw())) return false;
    }
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    if (FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr)) || FAILED(fr->SetSize(pxW, pxH))) {
        return false;
    }
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppPBGRA;
    fr->SetPixelFormat(&fmt);
    return SUCCEEDED(fr->WriteSource(bmp.Get(), nullptr)) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
}

host::HostModel SampleHostModel(bool running) {
    host::HostModel m;
    m.gpuName = L"NVIDIA GeForce RTX (sample)";
    m.encoderName = L"NVENC H.264";
    m.fingerprintHex = "A1B2C3D4E5F60718293A4B5C6D7E8F90A1B2C3D4E5F60718293A4B5C6D7E8F90";
    m.displays = {{L"Display 1", 2560, 1440}};
    m.config.useTls = true;
    m.config.allowLan = true;
    m.lanAddresses = {{"192.168.0.40", L"Ethernet", L"Ethernet", host::AdapterKind::Ethernet, true}};
    m.invitation = "orbit://192.168.0.40:47900/pair?fp=" + m.fingerprintHex;
    for (int i = 0; i < 2; ++i) {
        host::HostDeviceView d;
        d.id = "d" + std::to_string(i);
        d.label = i == 0 ? L"Living room PC" : L"Notebook";
        m.devices.push_back(d);
    }
    if (running) {
        m.phase = host::ServerPhase::Listening;
        m.code = "XXXX-XXXX-XXXX";  // never a real code; hidden in the UI anyway
        m.codeSecondsLeft = 512;
        m.codeLifetimeSeconds = 600;
    }
    return m;
}

}  // namespace

TEST(R41Snapshot, OffscreenRenders) {
    wchar_t dir[MAX_PATH]{};
    if (::GetEnvironmentVariableW(L"ORBITSTREAM_SNAPSHOT_DIR", dir, MAX_PATH) == 0) GTEST_SKIP() << "ORBITSTREAM_SNAPSHOT_DIR not set";
    const HRESULT co = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    const Language prev = CurrentLanguage();
    const struct {
        int w, h;
        float s;
    } sizes[] = {{1280, 720, 1.0f}, {1920, 1080, 1.5f}, {2560, 1440, 2.0f}};
    for (Language lang : {Language::PortugueseBr, Language::English}) {
        SetCurrentLanguage(lang);
        const std::wstring lt = lang == Language::English ? L"en" : L"pt";
        for (const auto& sz : sizes) {
            const std::wstring tag = std::format(L"{}_{}x{}_{}", lt, sz.w, sz.h, static_cast<int>(sz.s * 100));
            for (int running = 0; running < 2; ++running) {
                const auto hm = SampleHostModel(running == 1);
                for (int page = 0; page < 4; ++page) {
                    client::ClientSettings appearance;
                    HostConfig draft = hm.config;
                    host::HostShell shell(appearance, draft);
                    shell.Navigate(static_cast<host::HostPage>(page));
                    const auto pal = ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Blue);
                    const std::wstring path = std::format(L"{}\\host_p{}_{}_{}.png", dir, page, running ? L"listening" : L"stopped", tag);
                    EXPECT_TRUE(RenderPng(canvas, sz.w, sz.h, sz.s, pal, [&](ui::Ui& ui) {
                        host::HostActions out;
                        shell.Draw(ui, hm, out);
                    }, path));
                }
            }
            for (int page : {0, 1, 3, 4, 5}) {
                client::ClientSettings settings;
                client::ClientShell shell(settings);
                shell.Navigate(static_cast<client::Page>(page));
                const auto cm = SampleModel(false);
                const auto pal = ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Teal);
                const std::wstring path = std::format(L"{}\\client_p{}_{}.png", dir, page, tag);
                EXPECT_TRUE(RenderPng(canvas, sz.w, sz.h, sz.s, pal, [&](ui::Ui& ui) {
                    client::ShellActions out;
                    shell.Draw(ui, cm, out);
                }, path));
            }
        }
    }
    SetCurrentLanguage(prev);
    (void)co;  // COM stays initialised: the Canvas still owns Direct2D objects until the test ends
}

// ---- R4.1: simulated interaction (in-memory events only: no cursor, no window, no focus) -------

namespace {

// Drives one shell across frames, like the real window does, with synthetic events.
template <class Shell, class Model, class Actions>
struct SimSession {
    ui::Canvas& canvas;
    Shell& shell;
    const Model& model;
    ui::Size vp;
    ui::Ui ui{canvas};
    std::int64_t now = 0;
    Actions last{};

    void Frame(std::span<const ui::InputEvent> ev = {}) {
        now += 16'000;
        Actions out{};
        canvas.Begin(nullptr);
        ui.BeginFrame({vp, ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Blue), now, true}, ev);
        shell.Draw(ui, model, out);
        ui.EndFrame();
        canvas.End();
        last = std::move(out);
    }
    const ui::Element* Find(std::wstring_view name) const {
        // Last match = drawn on top / later on the page (e.g. the form button after the host rows).
        const ui::Element* hit = nullptr;
        for (const auto& e : ui.Elements())
            if (e.name == name && e.visible.w > 0) hit = &e;
        return hit;
    }
    bool Click(std::wstring_view name) {
        const auto* e = Find(name);
        if (!e) return false;
        const auto c = e->visible.Center();
        std::vector<ui::InputEvent> ev(3);
        ev[0].type = ui::InputEvent::Type::MouseMove;
        ev[1].type = ui::InputEvent::Type::MouseDown;
        ev[2].type = ui::InputEvent::Type::MouseUp;
        for (auto& x : ev) x.x = c.x, x.y = c.y;
        Frame(ev);
        return true;
    }
    void Type(std::wstring_view text) {
        std::vector<ui::InputEvent> ev;
        for (wchar_t ch : text) {
            ui::InputEvent e;
            e.type = ui::InputEvent::Type::Char;
            e.ch = ch;
            ev.push_back(e);
        }
        Frame(ev);
    }
    void Wheel(ui::Point at, float notches) {
        std::vector<ui::InputEvent> ev(2);
        ev[0].type = ui::InputEvent::Type::MouseMove;
        ev[1].type = ui::InputEvent::Type::Wheel;
        ev[1].wheel = notches;
        for (auto& x : ev) x.x = at.x, x.y = at.y;
        Frame(ev);
    }
};

}  // namespace

TEST(R41Interaction, HostSidebarClicksOpenTheRightPage) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    const Language prev = CurrentLanguage();
    SetCurrentLanguage(Language::English);
    const auto model = SampleHostModel(true);
    for (float scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
        client::ClientSettings appearance;
        HostConfig draft = model.config;
        host::HostShell shell(appearance, draft);
        SimSession<host::HostShell, host::HostModel, host::HostActions> s{canvas, shell, model, {1366 / scale, 768 / scale}};
        s.Frame();
        s.Frame();
        const std::pair<std::wstring_view, host::HostPage> nav[] = {{L"Library", host::HostPage::Library},
                                                                    {L"Devices & pairing", host::HostPage::Devices},
                                                                    {L"Settings", host::HostPage::Settings},
                                                                    {L"Dashboard", host::HostPage::Dashboard}};
        for (const auto& [name, page] : nav) {
            ASSERT_TRUE(s.Click(name)) << "no sidebar item '" << platform::WideToUtf8(std::wstring(name)) << "' at scale " << scale;
            s.Frame();
            EXPECT_EQ(shell.CurrentPage(), page) << platform::WideToUtf8(std::wstring(name)) << " at scale " << scale;
            // A sidebar click must never also trigger a page action (the R4 id-collision symptom).
            EXPECT_FALSE(s.last.start || s.last.stop || s.last.newCode || s.last.restartHosting || s.last.allowInput.has_value());
        }
    }
    SetCurrentLanguage(prev);
}

TEST(R41Interaction, ClientSidebarClicksOpenTheRightPage) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    const Language prev = CurrentLanguage();
    SetCurrentLanguage(Language::English);
    const auto model = SampleModel(false);
    for (float scale : {1.0f, 1.25f, 1.75f, 2.0f}) {
        client::ClientSettings settings;
        client::ClientShell shell(settings);
        SimSession<client::ClientShell, client::ShellModel, client::ShellActions> s{canvas, shell, model, {1920 / scale, 1080 / scale}};
        s.Frame();
        s.Frame();
        const std::pair<std::wstring_view, client::Page> nav[] = {{L"Computers", client::Page::Computers},
                                                                  {L"Settings", client::Page::Settings},
                                                                  {L"Diagnostics", client::Page::Diagnostics},
                                                                  {L"Home", client::Page::Home}};
        for (const auto& [name, page] : nav) {
            ASSERT_TRUE(s.Click(name)) << platform::WideToUtf8(std::wstring(name));
            s.Frame();
            EXPECT_EQ(shell.CurrentPage(), page) << platform::WideToUtf8(std::wstring(name)) << " at scale " << scale;
            EXPECT_FALSE(s.last.connect.has_value());
            EXPECT_FALSE(s.last.disconnect);
        }
    }
    SetCurrentLanguage(prev);
}

TEST(R41Interaction, ClientHomeConnectsWithAddressAndPortTyped) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    const Language prev = CurrentLanguage();
    SetCurrentLanguage(Language::English);
    client::ShellModel model = SampleModel(false);
    model.hosts.clear();
    client::ClientSettings settings;
    client::ClientShell shell(settings);
    SimSession<client::ClientShell, client::ShellModel, client::ShellActions> s{canvas, shell, model, {1280, 720}};
    s.Frame();
    s.Frame();
    ASSERT_TRUE(s.Click(L"Invitation (orbit://…) or saved address"));
    s.Type(L"192.168.0.40:47901");
    ASSERT_TRUE(s.Click(L"Pairing code (first time only)"));
    s.Type(L"  abcd efgh jkmn-pqrs-tvwx-yz01\r\n");  // R4.2: a pasted code with spaces, lower case and a line break
    s.Frame();
    ASSERT_TRUE(s.Click(L"Connect"));
    ASSERT_TRUE(s.last.connect.has_value());
    EXPECT_EQ(s.last.connect->host, "192.168.0.40");
    EXPECT_EQ(s.last.connect->port, "47901");
    EXPECT_EQ(s.last.connect->code, "ABCD-EFGH-JKMN-PQRS-TVWX-YZ01");
    // The code is single use: the form forgets it right after submitting.
    s.Frame();
    s.Frame();
    EXPECT_FALSE(s.last.connect.has_value());
    SetCurrentLanguage(prev);
}

TEST(R41Interaction, InvitationIsPassedThroughUnsplit) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    const Language prev = CurrentLanguage();
    SetCurrentLanguage(Language::English);
    client::ShellModel model = SampleModel(false);
    client::ClientSettings settings;
    client::ClientShell shell(settings);
    shell.Navigate(client::Page::Computers);
    SimSession<client::ClientShell, client::ShellModel, client::ShellActions> s{canvas, shell, model, {1600, 900}};
    s.Frame();
    s.Frame();
    const std::wstring inv = L"orbit://192.168.0.40:47900/pair?fp=" + std::wstring(64, L'A');
    ASSERT_TRUE(s.Click(L"Invitation (orbit://…) or saved address"));
    s.Type(inv);
    s.Frame();
    ASSERT_TRUE(s.Click(L"Connect"));  // the form button (drawn after the saved-computer rows)
    ASSERT_TRUE(s.last.connect.has_value());
    EXPECT_EQ(s.last.connect->host, platform::WideToUtf8(inv));  // parsed and pinned by the connection thread
    SetCurrentLanguage(prev);
}

TEST(R41Interaction, WheelScrollsLongPagesAndControlsMoveWithIt) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    const Language prev = CurrentLanguage();
    SetCurrentLanguage(Language::English);
    const auto model = SampleHostModel(true);
    client::ClientSettings appearance;
    HostConfig draft = model.config;
    host::HostShell shell(appearance, draft);
    SimSession<host::HostShell, host::HostModel, host::HostActions> s{canvas, shell, model, {1280, 640}};
    s.Frame();
    s.Frame();
    std::wstring clip;
    s.ui.setClipboard = [&](std::wstring_view t) { clip = t; };  // never the real clipboard
    const auto* before = s.Find(L"Copy");
    ASSERT_NE(before, nullptr);
    const float y0 = before->rect.y;
    s.Wheel({800, 400}, -3);
    for (int i = 0; i < 40; ++i) s.Frame();  // let the smooth scroll settle
    const auto* after = s.Find(L"Copy");
    const float y1 = after ? after->rect.y : -1e9f;
    EXPECT_LT(y1, y0 - 50) << "the dashboard did not scroll";
    // Whatever moved must still be clickable where it is drawn now.
    if (after && after->visible.h > 6) {
        ASSERT_TRUE(s.Click(L"Copy"));
        EXPECT_EQ(clip, platform::Utf8ToWide(model.invitation));
    }
    SetCurrentLanguage(prev);
}

TEST(R433, EndingStreamBeforeFullscreenAcknowledgementRequestsWindowedState) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    client::ClientSettings settings;
    settings.autoFullscreen = true;
    client::ClientShell shell(settings);
    auto model = SampleModel(false);
    model.phase = client::ConnPhase::Connected;
    model.fullscreen = false;
    model.gameState = net::GameSessionState::Playing;
    SimSession<client::ClientShell, client::ShellModel, client::ShellActions> sim{canvas, shell, model, {1280, 720}};
    sim.Frame();
    ASSERT_EQ(sim.last.requestedFullscreen, std::optional<bool>(true));
    model.gameState = net::GameSessionState::GameSelection;
    sim.Frame();
    EXPECT_EQ(sim.last.requestedFullscreen, std::optional<bool>(false));
}
