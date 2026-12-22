#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "library/GameLibrary.h"

using namespace orbit;
using namespace orbit::library;

namespace {

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        path = std::filesystem::temp_directory_path() / ("orbit_lib_test_" + GenerateGameId("dir"));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::filesystem::path TouchExe(const std::filesystem::path& dir, const std::wstring& name = L"game.exe") {
    const auto p = dir / name;
    std::ofstream out(p, std::ios::binary);
    out << "MZ";
    return p;
}

}  // namespace

TEST(GameLibrary, AddEditRemoveToggleAndPersistenceRoundTrip) {
    TempDir tmp;
    const auto exe1 = TouchExe(tmp.path, L"test_game.exe");
    const auto exe2 = TouchExe(tmp.path, L"other_game.exe");
    const auto conf = tmp.path / "games.conf";

    GameLibrary lib;
    GameEntry g1;
    g1.id = GenerateGameId("Sample Game!");
    g1.title = "Sample Game!";
    g1.executablePath = exe1.wstring();
    g1.workingDirectory = tmp.path.wstring();
    g1.launchArgs = L"--windowed --secret-host-flag";
    g1.remoteEnabled = true;

    ASSERT_TRUE(lib.AddGame(g1).has_value());
    EXPECT_EQ(lib.Size(), 1u);

    GameEntry g2;
    g2.id = "disabled_game";
    g2.title = "Disabled Game";
    g2.executablePath = exe2.wstring();
    g2.remoteEnabled = false;
    ASSERT_TRUE(lib.AddGame(g2).has_value());

    ASSERT_TRUE(lib.Save(conf).has_value());

    GameLibrary reloaded;
    ASSERT_TRUE(reloaded.Load(conf).has_value());
    ASSERT_EQ(reloaded.Size(), 2u);
    auto found = reloaded.FindById(g1.id);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->title, "Sample Game!");
    EXPECT_EQ(found->launchArgs, L"--windowed --secret-host-flag");

    // Public catalog contains ONLY authorized games and NEVER exposes paths or args.
    const auto pub = reloaded.ListAuthorizedPublic();
    ASSERT_EQ(pub.size(), 1u);
    EXPECT_EQ(pub[0].id, g1.id);
    EXPECT_EQ(pub[0].title, "Sample Game!");

    // Edit & toggle & remove
    g1.title = "Sample Game Edited";
    ASSERT_TRUE(reloaded.UpdateGame(g1).has_value());
    EXPECT_EQ(reloaded.FindById(g1.id)->title, "Sample Game Edited");
    ASSERT_TRUE(reloaded.SetRemoteEnabled(g1.id, false).has_value());
    EXPECT_TRUE(reloaded.ListAuthorizedPublic().empty());
    ASSERT_TRUE(reloaded.RemoveGame(g2.id).has_value());
    EXPECT_EQ(reloaded.Size(), 1u);
}

TEST(GameLibrary, LaunchValidationRejectsUnauthorizedMissingAndUnsafePaths) {
    TempDir tmp;
    const auto exe = TouchExe(tmp.path, L"ok.exe");

    GameLibrary lib;
    GameEntry ok;
    ok.id = "valid-game";
    ok.title = "Valid Game";
    ok.executablePath = exe.wstring();
    ok.remoteEnabled = true;
    ASSERT_TRUE(lib.AddGame(ok).has_value());

    GameEntry dis = ok;
    dis.id = "disabled-game";
    dis.remoteEnabled = false;
    ASSERT_TRUE(lib.AddGame(dis).has_value());

    EXPECT_TRUE(lib.ValidateLaunchRequest("valid-game").has_value());
    EXPECT_EQ(lib.ValidateLaunchRequest("unknown-game").error().code, ErrorCode::PermissionDenied);
    EXPECT_EQ(lib.ValidateLaunchRequest("disabled-game").error().code, ErrorCode::PermissionDenied);
    EXPECT_EQ(lib.ValidateLaunchRequest("../evil").error().code, ErrorCode::InvalidArgument);

    // Reject non-.exe and traversal paths at registration time.
    GameEntry bat = ok;
    bat.id = "bad-ext";
    const auto batPath = tmp.path / "run.bat";
    { std::ofstream f(batPath); f << "echo hi"; }
    bat.executablePath = batPath.wstring();
    EXPECT_FALSE(lib.AddGame(bat).has_value());

    GameEntry trav = ok;
    trav.id = "trav";
    trav.executablePath = (tmp.path / L".." / tmp.path.filename() / L"ok.exe").wstring();
    EXPECT_EQ(lib.AddGame(trav).error().code, ErrorCode::PermissionDenied);
}
