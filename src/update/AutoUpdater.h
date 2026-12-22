#pragma once

// R9.0: updates from GitHub Releases (or any HTTPS address that returns the same JSON).
//
//   check    GET the feed, compare its tag with this build
//   install  only after the user clicked "Atualizar e reiniciar":
//            download SHA256SUMS.txt and the .zip -> verify SHA-256 -> validate every entry name -> extract to a new staging
//            folder -> the application closes -> apply_update.ps1 swaps the files (with backup and rollback) and starts it again
//
// Nothing is extracted before its hash matched, and any failure deletes the staging folder. Settings, paired devices,
// certificates and logs live in %LOCALAPPDATA%\OrbitStream and are never part of the swap.
// Limit: the hash proves an intact download of what the release published; it is not a publisher signature.

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/Result.h"

namespace orbit::update {

using Version = std::array<int, 4>;
// "R9.0", "v9.0", "9.0.1", "OrbitStream-dev-r9.0"; "v0.9.0" (0.x.y tags) is R9.0.
[[nodiscard]] std::optional<Version> ParseVersion(std::string_view text);
[[nodiscard]] std::string VersionLabel(const Version& v);  // "R9.0", "R9.0.1"

struct Release {
    Version version{};
    std::string label;  // from `version`, safe as a folder name
    std::string zipName, zipUrl, sumsUrl;
};

enum class UpdateError : std::uint8_t {
    None, NotConfigured, Network, NoRelease, BadFeed, MissingAssets, HashMismatch, UnsafePackage, ExtractFailed, NotWritable, Cancelled, SwapFailed
};
template <class T>
using Outcome = std::expected<T, UpdateError>;

// "owner/repo" -> https://api.github.com/repos/owner/repo/releases/latest; an https:// URL is used as it is (http:// only
// for this PC). Empty result: not configured or not acceptable. `setting` empty = the address built in (ORBIT_UPDATE_FEED).
[[nodiscard]] std::string ResolveFeedUrl(std::string_view setting);
[[nodiscard]] bool UrlAllowed(std::string_view url);
[[nodiscard]] Outcome<Release> ParseRelease(std::string_view json);
[[nodiscard]] Outcome<Release> FetchLatest(const std::string& feedUrl, std::stop_token stop = {});
// The hash of `file` in a sha256sum-style list.
[[nodiscard]] std::optional<std::string> HashFor(std::string_view sums, std::string_view file);
// Every entry of the zip is a plain relative path (no "..", drive, device name, link, duplicate).
struct ZipEntry {
    std::string name;  // '/' separators
    std::uint64_t size = 0;
    bool directory = false;
};
[[nodiscard]] Outcome<std::vector<ZipEntry>> ReadZipEntries(const std::filesystem::path& zip);
// Returns the folder inside `versionDir` that holds the verified package. On any error versionDir is deleted.
[[nodiscard]] Outcome<std::filesystem::path> DownloadAndStage(const Release& r, const std::filesystem::path& versionDir,
                                                              const std::string& requiredFile, std::stop_token stop,
                                                              const std::function<void(float)>& progress = {});

struct SwapPlan {
    std::filesystem::path package, target;  // staged files -> installed folder
    std::string exe;                        // started again from `target`
    std::string previousLabel;              // names the folder in target\.backup
    std::filesystem::path resultFile;       // "ok ..." / "rolled back ..." / "failed ..."
    std::uint32_t waitPid = 0;
    bool launch = true;
};
// Writes apply_update.ps1 next to the package and starts it hidden. The returned process handle belongs to the caller.
[[nodiscard]] Result<void*> StartSwap(const SwapPlan& plan);
[[nodiscard]] bool FolderWritable(const std::filesystem::path& dir);

enum class UpdateState : std::uint8_t { Idle, Checking, UpToDate, Available, Downloading, Ready, Failed };
struct UpdateView {
    UpdateState state = UpdateState::Idle;
    UpdateError error = UpdateError::None;
    std::string current, available;
    float progress = 0;
    bool configured = false;
    std::string lastResult;  // of the swap that ran before this start
};

class AutoUpdater {
public:
    AutoUpdater(std::string currentLabel, std::filesystem::path updatesRoot, std::filesystem::path exePath);
    ~AutoUpdater();
    std::function<void()> onChange;  // set before use; called from the worker thread when the view changed
    void SetFeed(std::string_view setting);  // "" = built in
    void Check();                            // asynchronous
    void Install();                          // asynchronous; only from the user's click. Ends in Ready or Failed
    void Cancel();
    [[nodiscard]] Status SwapAndRestart();   // state Ready: starts the helper; the application must close now
    [[nodiscard]] UpdateView View() const;
    // At start: result of the swap that just ran ("" = none), and removal of its staged copy.
    std::string TakeLastResult();

private:
    void Set(UpdateState s, UpdateError e = UpdateError::None);
    void Changed() const { if (onChange) onChange(); }
    std::string currentLabel_;
    std::filesystem::path root_, exe_;
    mutable std::mutex mutex_;
    std::string feed_;
    UpdateView view_;
    std::optional<Release> release_;
    std::filesystem::path package_;
    std::atomic<float> progress_{0};
    std::jthread worker_;  // declared last
};

}  // namespace orbit::update
