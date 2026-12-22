#pragma once

#include <windows.h>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/Result.h"
#include "host/GameProcessModel.h"
#include "library/GameLibrary.h"
#include "platform/Win32.h"

namespace orbit::host {

enum class GameLaunchMode : std::uint8_t { Executable, Steam, Attached };
[[nodiscard]] std::string_view ToString(GameLaunchMode m) noexcept;

struct GameExitInfo {
    std::uint32_t pid = 0;
    std::wstring image;
    std::uint32_t exitCode = 0;
    bool known = false;
};

// Exit codes in the NTSTATUS error range (0xC0000000+) are crashes (access violation,
// stack overflow, fail-fast, ...). Everything else is a normal exit.
[[nodiscard]] bool IsCrashExitCode(std::uint32_t code) noexcept;

// Tracks the processes of one authorised game session by stable identity
// (pid + creation time, verified full image path), not by bare PIDs, and selects
// its capture window. Handles launcher -> game transitions (Steam relaunch,
// launcher executables) and already-running instances. Never launches arbitrary
// paths or shells; window titles are never used for identification.
class GameSessionProcess {
public:
    // Launches (or attaches to) the authorised game. Does not wait for a window.
    static Result<std::unique_ptr<GameSessionProcess>> Start(const library::GameEntry& game);
    ~GameSessionProcess();
    GameSessionProcess(const GameSessionProcess&) = delete;
    GameSessionProcess& operator=(const GameSessionProcess&) = delete;

    // Re-scans the system (cheap: one Toolhelp snapshot, OpenProcess only for candidates).
    void Refresh();

    [[nodiscard]] bool IsAlive();
    [[nodiscard]] bool HasGameImage();
    [[nodiscard]] std::size_t TrackedCount();
    // Best capture window right now, or nullptr. `current` is kept on ties / while minimized.
    [[nodiscard]] HWND SelectWindow(HWND current);
    [[nodiscard]] bool IsTargetWindowForeground(HWND target);
    [[nodiscard]] bool IsPidInTree(DWORD pid);
    // Process whose tree is captured for audio: newest verified game image, else the launched root.
    [[nodiscard]] DWORD AudioRootPid();
    [[nodiscard]] std::optional<GameExitInfo> LastExit();

    [[nodiscard]] GameLaunchMode Mode() const noexcept { return mode_; }
    [[nodiscard]] bool LaunchedByOrbit() const noexcept { return mode_ != GameLaunchMode::Attached || owned_; }
    // An attached instance that OrbitStream itself launched earlier (resume after reconnect) may be closed.
    void MarkOwnedByOrbit() noexcept { owned_ = true; }
    [[nodiscard]] std::string GameId() const { return gameId_; }
    [[nodiscard]] std::string GameTitle() const { return gameTitle_; }
    [[nodiscard]] DWORD RootPid() const noexcept { return rootPid_; }

    // WM_CLOSE to the game's top-level windows, wait, then terminate what is left —
    // only for sessions OrbitStream launched. Attached games are never closed.
    void CloseGame(std::uint32_t gracefulWaitMs);

private:
    GameSessionProcess(const library::GameEntry& game, ProcessModelOptions options);
    void RefreshLocked();
    void OnAdoptedLocked(const TrackedProcess& t);
    [[nodiscard]] std::vector<WindowInfo> EnumerateTreeWindowsLocked() const;

    std::string gameId_;
    std::string gameTitle_;
    GameLaunchMode mode_ = GameLaunchMode::Executable;
    bool owned_ = false;
    DWORD rootPid_ = 0;

    std::mutex mutex_;
    ProcessTreeModel model_;
    std::map<ProcessKey, platform::UniqueHandle> handles_;  // SYNCHRONIZE | QUERY_LIMITED per tracked process
    std::map<ProcessKey, std::wstring> images_;
    std::optional<GameExitInfo> lastExit_;
    platform::UniqueHandle launcherHandle_;  // steam.exe forwarder (Steam mode): diagnostics only
};

}  // namespace orbit::host
