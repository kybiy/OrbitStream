#pragma once

// Pure (Win32-free) game process identity and window selection logic, so the
// rules that decide "which process is the game" and "which window is captured"
// can be tested with synthetic snapshots (Steam relaunch, launcher -> game,
// PID reuse, splash windows) without starting real games.

#include <compare>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace orbit::host {

// Lower-case, backslash-separated form used for executable identity comparison.
[[nodiscard]] std::wstring NormalizeImagePath(std::wstring_view path);
[[nodiscard]] std::wstring ImageFileName(std::wstring_view normalizedPath);
// True for known crash-reporter / error-dialog helper executables (e.g. Unreal CrashReportClient.exe,
// UnityCrashHandler64.exe, WerFault.exe) that must never be adopted as the streamed game window.
[[nodiscard]] bool IsCrashReporterExecutable(std::wstring_view normalizedFileName) noexcept;

// One row of a system process snapshot (Toolhelp: pid, parent pid, image file name).
struct ProcessSnapshotEntry {
    std::uint32_t pid = 0;
    std::uint32_t parentPid = 0;
    std::wstring exeName;  // file name only, any case
};

// Details that need an OpenProcess call: resolved lazily, only for candidates.
struct ProcessDetails {
    std::uint64_t createTime = 0;  // FILETIME as 100 ns units
    std::wstring imagePath;        // full Win32 path
};

// A process is identified by (pid, creation time): a reused PID never matches.
struct ProcessKey {
    std::uint32_t pid = 0;
    std::uint64_t createTime = 0;
    auto operator<=>(const ProcessKey&) const = default;
};

enum class AdoptReason : std::uint8_t {
    Launched,           // started by OrbitStream (Executable mode root)
    Child,              // created by a tracked process after it started
    ExecutableIdentity, // verified game image started after Play (Steam relaunch, launcher -> game)
    AlreadyRunning,     // verified game image that was already running (attach)
};
[[nodiscard]] std::string_view ToString(AdoptReason r) noexcept;

struct TrackedProcess {
    ProcessKey key;
    std::uint32_t parentPid = 0;
    std::wstring imagePath;  // normalized
    AdoptReason reason = AdoptReason::Launched;
    bool isGameImage = false;
};

struct ProcessModelOptions {
    std::vector<std::wstring> gameImagePaths;  // verified game executables (any case / slashes)
    std::uint64_t launchTime = 0;              // 100 ns FILETIME of the Play request
    std::uint64_t launchSlack = 20'000'000;    // 2 s tolerance between our clock read and process creation
    bool adoptAlreadyRunning = false;          // accept matching images created before launchTime
};

class ProcessTreeModel {
public:
    using Resolver = std::function<std::optional<ProcessDetails>(std::uint32_t pid)>;

    explicit ProcessTreeModel(ProcessModelOptions options);

    // Roots started by OrbitStream itself. Its descendants are tracked too.
    void AddLaunched(ProcessKey key, std::wstring_view imagePath);

    // Applies a snapshot: drops processes that are gone or whose PID was reused,
    // adopts verified children and verified game images. Returns the newly adopted.
    std::vector<TrackedProcess> Update(std::span<const ProcessSnapshotEntry> snapshot, const Resolver& resolve);

    void Remove(const ProcessKey& key);

    [[nodiscard]] const std::vector<TrackedProcess>& Tracked() const noexcept { return tracked_; }
    [[nodiscard]] bool Empty() const noexcept { return tracked_.empty(); }
    [[nodiscard]] bool HasGameImage() const noexcept;
    [[nodiscard]] std::set<std::uint32_t> Pids() const;
    // Game-image pids mapped to creation time (newer instances win window ties).
    [[nodiscard]] std::map<std::uint32_t, std::uint64_t> GameImagePids() const;
    [[nodiscard]] bool IsGameImage(std::wstring_view path) const;

private:
    [[nodiscard]] const TrackedProcess* FindByPid(std::uint32_t pid) const;

    ProcessModelOptions options_;
    std::set<std::wstring> gameImages_;     // normalized full paths
    std::set<std::wstring> gameFileNames_;  // normalized file names
    std::vector<TrackedProcess> tracked_;
    struct Rejected {
        std::uint32_t parentPid;
        std::wstring exeName;
    };
    std::map<std::uint32_t, Rejected> rejected_;  // avoid re-resolving the same non-candidate every poll
};

// ---- window selection ---------------------------------------------------------

struct WindowInfo {
    std::uintptr_t handle = 0;
    std::uint32_t pid = 0;
    bool visible = false;
    bool cloaked = false;
    bool owned = false;
    bool toolWindow = false;
    bool iconic = false;
    std::int32_t clientWidth = 0;
    std::int32_t clientHeight = 0;
    std::wstring className;
};

inline constexpr std::int32_t kMinGameClientWidth = 320;
inline constexpr std::int32_t kMinGameClientHeight = 200;

// True for windows that can never be the game's render window (IME, dialogs, consoles, ...).
[[nodiscard]] bool IsExcludedWindowClass(std::wstring_view className) noexcept;

// Picks the capture target among windows of tracked processes. Window titles are
// never used. Windows of verified game images win over other tree members; ties go to
// the newest game instance, then to the larger client area. Minimized windows are
// only returned when `allowIconic` (keeping an already-selected target while paused).
[[nodiscard]] std::optional<WindowInfo> SelectGameWindow(std::span<const WindowInfo> windows,
                                                         const std::map<std::uint32_t, std::uint64_t>& gameImagePids,
                                                         const std::set<std::uint32_t>& treePids,
                                                         std::uintptr_t currentHandle = 0);

// Requires a candidate to stay the selection for `stableUs` before capture starts,
// which rejects short-lived splash / bootstrap windows.
class WindowStabilityGate {
public:
    explicit WindowStabilityGate(std::int64_t stableUs) : stableUs_(stableUs) {}
    // Returns the handle once it has been the continuous selection for stableUs.
    [[nodiscard]] std::optional<std::uintptr_t> Observe(std::optional<std::uintptr_t> candidate, std::int64_t nowUs);
    void Reset() noexcept { current_ = 0; sinceUs_ = 0; }

private:
    std::int64_t stableUs_;
    std::uintptr_t current_ = 0;
    std::int64_t sinceUs_ = 0;
};

}  // namespace orbit::host
