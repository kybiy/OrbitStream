#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <vector>

#include "host/CaptureHealth.h"
#include "host/GameProcessModel.h"
#include "host/SteamLocator.h"
#include "library/GameLibrary.h"

using namespace orbit;
using namespace orbit::host;

namespace {

constexpr std::uint64_t kLaunch = 133'000'000'000'000'000;  // a 2022-era FILETIME (100 ns units)
constexpr std::uint64_t kSec = 10'000'000;
const std::wstring kPeak = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\PEAK\\PEAK.exe";

// Synthetic system: snapshot rows + per-pid details.
struct FakeSystem {
    std::vector<ProcessSnapshotEntry> rows;
    std::map<std::uint32_t, ProcessDetails> details;

    void Add(std::uint32_t pid, std::uint32_t ppid, std::wstring path, std::uint64_t created) {
        const auto slash = path.find_last_of(L'\\');
        rows.push_back({pid, ppid, path.substr(slash + 1)});
        details[pid] = ProcessDetails{created, std::move(path)};
    }
    void Kill(std::uint32_t pid) {
        std::erase_if(rows, [&](const auto& r) { return r.pid == pid; });
        details.erase(pid);
    }
    ProcessTreeModel::Resolver Resolver() {
        return [this](std::uint32_t pid) -> std::optional<ProcessDetails> {
            const auto it = details.find(pid);
            if (it == details.end()) return std::nullopt;
            return it->second;
        };
    }
};

ProcessModelOptions PeakOptions(bool attach = false) {
    ProcessModelOptions o;
    o.gameImagePaths = {kPeak};
    o.launchTime = kLaunch;
    o.adoptAlreadyRunning = attach;
    return o;
}

}  // namespace

// Regression for the R2 PEAK failure: the directly started PEAK.exe exits ~7 s after launch and
// Steam relaunches PEAK.exe as its own child. The relaunched instance must be adopted.
TEST(GameProcessModel, SteamRelaunchOfDirectlyStartedGameIsAdoptedByExecutableIdentity) {
    FakeSystem sys;
    sys.Add(20532, 4, L"C:\\Program Files (x86)\\Steam\\steam.exe", kLaunch - 3600 * kSec);
    sys.Add(5820, 21792, kPeak, kLaunch + 1);
    sys.Add(14644, 5820, L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\PEAK\\UnityCrashHandler64.exe", kLaunch + 2);

    ProcessTreeModel model(PeakOptions());
    model.AddLaunched({5820, kLaunch + 1}, kPeak);
    auto adopted = model.Update(sys.rows, sys.Resolver());
    ASSERT_EQ(adopted.size(), 1u);
    EXPECT_EQ(adopted[0].key.pid, 14644u);
    EXPECT_EQ(adopted[0].reason, AdoptReason::Child);
    EXPECT_FALSE(adopted[0].isGameImage);

    // t = 5.6 s: Steam starts the real game.
    sys.Add(24368, 20532, L"c:\\program files (x86)\\steam\\steamapps\\common\\peak\\PEAK.exe", kLaunch + 56 * kSec / 10);
    adopted = model.Update(sys.rows, sys.Resolver());
    ASSERT_EQ(adopted.size(), 1u);
    EXPECT_EQ(adopted[0].key.pid, 24368u);
    EXPECT_EQ(adopted[0].reason, AdoptReason::ExecutableIdentity);
    EXPECT_TRUE(adopted[0].isGameImage);
    EXPECT_FALSE(model.Pids().contains(20532u)) << "steam.exe must never be adopted";

    // t = 7 s: bootstrap instance and its crash handler exit; the session stays alive.
    sys.Kill(5820);
    sys.Kill(14644);
    (void)model.Update(sys.rows, sys.Resolver());
    EXPECT_FALSE(model.Empty());
    const auto games = model.GameImagePids();
    ASSERT_EQ(games.size(), 1u);
    EXPECT_EQ(games.begin()->first, 24368u);
}

TEST(GameProcessModel, ReusedPidIsDroppedAndNotTreatedAsChild) {
    FakeSystem sys;
    sys.Add(100, 1, kPeak, kLaunch + 1);
    ProcessTreeModel model(PeakOptions());
    model.AddLaunched({100, kLaunch + 1}, kPeak);
    (void)model.Update(sys.rows, sys.Resolver());
    ASSERT_TRUE(model.Pids().contains(100u));

    // pid 100 exits and the number is reused by an unrelated process; an old process (created
    // before the reuse) lists 100 as parent. Neither may be tracked.
    sys.Kill(100);
    sys.Add(100, 1, L"C:\\Windows\\notepad.exe", kLaunch + 50 * kSec);
    sys.Add(300, 100, L"C:\\Tools\\other.exe", kLaunch + 10 * kSec);
    (void)model.Update(sys.rows, sys.Resolver());
    EXPECT_TRUE(model.Empty());
    EXPECT_FALSE(model.Pids().contains(300u));
}

TEST(GameProcessModel, SameFileNameInAnotherFolderOrOlderInstanceIsRejected) {
    FakeSystem sys;
    sys.Add(10, 1, L"D:\\Other\\PEAK.exe", kLaunch + 5 * kSec);  // same name, different path
    sys.Add(11, 1, kPeak, kLaunch - 600 * kSec);                  // the real game, but started 10 min earlier
    ProcessTreeModel model(PeakOptions(/*attach=*/false));
    (void)model.Update(sys.rows, sys.Resolver());
    EXPECT_TRUE(model.Empty());

    ProcessTreeModel attach(PeakOptions(/*attach=*/true));
    auto adopted = attach.Update(sys.rows, sys.Resolver());
    ASSERT_EQ(adopted.size(), 1u);
    EXPECT_EQ(adopted[0].key.pid, 11u);
    EXPECT_EQ(adopted[0].reason, AdoptReason::AlreadyRunning);
}

TEST(GameProcessModel, LauncherToGameChildChainIsTracked) {
    FakeSystem sys;
    const std::wstring launcher = L"C:\\Games\\Foo\\Launcher.exe";
    const std::wstring game = L"C:\\Games\\Foo\\bin\\FooGame.exe";
    sys.Add(50, 1, launcher, kLaunch + 1);
    ProcessModelOptions o;
    o.gameImagePaths = {launcher, game};
    o.launchTime = kLaunch;
    ProcessTreeModel model(o);
    model.AddLaunched({50, kLaunch + 1}, launcher);
    sys.Add(51, 50, game, kLaunch + 3 * kSec);
    sys.Add(52, 51, L"C:\\Games\\Foo\\bin\\helper.exe", kLaunch + 4 * kSec);
    auto adopted = model.Update(sys.rows, sys.Resolver());
    EXPECT_EQ(adopted.size(), 2u);
    sys.Kill(50);
    (void)model.Update(sys.rows, sys.Resolver());
    EXPECT_TRUE(model.HasGameImage());
    EXPECT_EQ(model.Pids(), (std::set<std::uint32_t>{51, 52}));
}

TEST(GameWindowSelection, PrefersNewestGameInstanceAndRejectsHelperWindows) {
    std::vector<WindowInfo> w;
    auto add = [&](std::uintptr_t h, std::uint32_t pid, int cw, int ch, std::wstring cls) {
        WindowInfo i;
        i.handle = h;
        i.pid = pid;
        i.visible = true;
        i.clientWidth = cw;
        i.clientHeight = ch;
        i.className = std::move(cls);
        w.push_back(i);
    };
    add(0x10, 5820, 2560, 1440, L"UnityWndClass");   // bootstrap instance (older)
    add(0x20, 24368, 2560, 1440, L"UnityWndClass");  // relaunched real game (newer)
    add(0x30, 24368, 0, 0, L"IME");
    add(0x40, 14644, 3000, 2000, L"CrashHandler");   // big, but not a game image
    const std::map<std::uint32_t, std::uint64_t> games{{5820, kLaunch + 1}, {24368, kLaunch + 56 * kSec / 10}};
    const std::set<std::uint32_t> tree{5820, 24368, 14644};
    auto pick = SelectGameWindow(w, games, tree);
    ASSERT_TRUE(pick.has_value());
    EXPECT_EQ(pick->handle, 0x20u);
}

TEST(GameWindowSelection, IgnoresHiddenCloakedOwnedTinyAndForeignWindowsButKeepsMinimizedCurrent) {
    std::vector<WindowInfo> w(6);
    for (std::size_t i = 0; i < w.size(); ++i) {
        w[i].handle = 0x100 + i;
        w[i].pid = 7;
        w[i].visible = true;
        w[i].clientWidth = 1280;
        w[i].clientHeight = 720;
        w[i].className = L"GameWnd";
    }
    w[0].visible = false;
    w[1].cloaked = true;
    w[2].owned = true;
    w[3].clientWidth = 300;  // splash-sized
    w[4].pid = 99;           // not in the game tree, even if titled like the game
    w[5].iconic = true;
    const std::map<std::uint32_t, std::uint64_t> games{{7, 1}};
    const std::set<std::uint32_t> tree{7};
    EXPECT_FALSE(SelectGameWindow(w, games, tree).has_value());
    auto keep = SelectGameWindow(w, games, tree, 0x105);
    ASSERT_TRUE(keep.has_value());
    EXPECT_EQ(keep->handle, 0x105u);
}

TEST(GameWindowSelection, StabilityGateRejectsShortLivedSplashWindows) {
    WindowStabilityGate gate(1'500'000);
    EXPECT_FALSE(gate.Observe(0xA, 0).has_value());
    EXPECT_FALSE(gate.Observe(0xA, 1'000'000).has_value());
    EXPECT_FALSE(gate.Observe(0xB, 1'200'000).has_value());  // splash replaced by the game window
    EXPECT_FALSE(gate.Observe(0xB, 2'600'000).has_value());
    auto ok = gate.Observe(0xB, 2'700'000);
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(*ok, 0xBu);
    EXPECT_FALSE(gate.Observe(std::nullopt, 2'800'000).has_value());
}

TEST(SteamLocator, ParsesAppManifestAndVerifiesInstallFolder) {
    const char* acf = R"("AppState"
{
	"appid"		"3527290"
	"name"		"PEAK"
	"installdir"		"PEAK"
	"buildid"		"26542162"
	"InstalledDepots"
	{
		"3527291" { "manifest" "1" "size" "2" }
	}
})";
    auto m = ParseSteamAppManifest(acf);
    ASSERT_TRUE(m.has_value()) << m.error().Describe();
    EXPECT_EQ(m->appId, 3527290u);
    EXPECT_EQ(m->installDir, "PEAK");
    EXPECT_EQ(m->buildId, "26542162");

    EXPECT_FALSE(ParseSteamAppManifest(R"("AppState" { "appid" "1" "installdir" "..\\Windows" })").has_value());
    EXPECT_FALSE(ParseSteamAppManifest(R"("AppState" { "name" "x" })").has_value());

    const auto split = SplitSteamPath(L"D:\\SteamLibrary\\steamapps\\common\\PEAK\\PEAK.exe");
    ASSERT_TRUE(split.has_value());
    EXPECT_EQ(split->installDir, L"PEAK");
    EXPECT_EQ(split->steamappsDir, std::filesystem::path(L"D:\\SteamLibrary\\steamapps"));
    EXPECT_FALSE(SplitSteamPath(L"C:\\Games\\PEAK\\PEAK.exe").has_value());
}

TEST(GameLibraryR3, LaunchFieldsRoundTripAndOldFilesStayValid) {
    const auto dir = std::filesystem::temp_directory_path() / "orbit_r3_lib_test";
    std::filesystem::create_directories(dir);
    const auto exe = dir / "game.exe";
    { std::ofstream(exe) << "x"; }
    const auto file = dir / "games.conf";
    {
        std::ofstream out(file);
        out << "[game:old-1]\ntitle = Old\nexe = " << exe.string() << "\nremote_enabled = true\n";
    }
    library::GameLibrary lib;
    ASSERT_TRUE(lib.Load(file).has_value());
    auto g = lib.FindById("old-1");
    ASSERT_TRUE(g.has_value());
    EXPECT_EQ(g->steamAppId, 0u);
    EXPECT_EQ(g->launchTimeoutSec, library::kDefaultLaunchTimeoutSec);
    EXPECT_TRUE(g->attachIfRunning);

    g->steamAppId = 3527290;
    g->launchTimeoutSec = 45;
    g->attachIfRunning = false;
    g->gameExecutablePath = exe.wstring();
    ASSERT_TRUE(lib.UpdateGame(*g).has_value());
    ASSERT_TRUE(lib.Save(file).has_value());
    library::GameLibrary again;
    ASSERT_TRUE(again.Load(file).has_value());
    auto r = again.FindById("old-1");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->steamAppId, 3527290u);
    EXPECT_EQ(r->launchTimeoutSec, 45u);
    EXPECT_FALSE(r->attachIfRunning);
    EXPECT_EQ(r->gameExecutablePath, exe.wstring());

    g->launchTimeoutSec = 5;
    EXPECT_FALSE(lib.UpdateGame(*g).has_value());
    std::filesystem::remove_all(dir);
}

TEST(CaptureHealth, DarkScenesAreHealthyOnlySustainedPureBlackIsSuspected) {
    CaptureHealthMonitor m;
    m.Start(0);
    EXPECT_EQ(m.Evaluate(1'000'000), CaptureHealth::WaitingFirstFrame);
    EXPECT_EQ(m.Evaluate(6'000'000), CaptureHealth::Stalled);

    // A dark scene: mostly black with a dim HUD pixel (luma 20) -> healthy forever.
    std::int64_t t = 6'000'000;
    for (int i = 0; i < 30; ++i, t += 1'000'000) {
        m.OnNewFrame(t);
        m.OnLuma(LumaSample{20, 2}, t);
        EXPECT_EQ(m.Evaluate(t), CaptureHealth::Healthy);
    }
    // Pure black for 10 s -> suspected; first non-black sample clears it.
    const std::int64_t blackStart = t;
    for (; t <= blackStart + 10'000'000; t += 500'000) {
        m.OnNewFrame(t);
        m.OnLuma(LumaSample{0, 0}, t);
    }
    EXPECT_EQ(m.Evaluate(t), CaptureHealth::SuspectedBlack);
    m.OnLuma(LumaSample{90, 30}, t);
    EXPECT_EQ(m.Evaluate(t), CaptureHealth::Healthy);
    m.SetPaused(true);
    EXPECT_EQ(m.Evaluate(t + 60'000'000), CaptureHealth::Paused);

    const std::uint8_t px[8] = {0, 0, 0, 255, 255, 255, 255, 255};  // black + white BGRA
    const auto l = ComputeLuma(px);
    EXPECT_EQ(l.maxLuma, 255);
    EXPECT_EQ(l.meanLuma, 127);
}
