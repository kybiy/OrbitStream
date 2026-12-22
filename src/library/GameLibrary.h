#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"

namespace orbit::library {

inline constexpr std::size_t kMaxPublicArtworkBytes = 64 * 1024;
inline constexpr std::uint32_t kDefaultLaunchTimeoutSec = 120;
inline constexpr std::uint32_t kMinLaunchTimeoutSec = 10;
inline constexpr std::uint32_t kMaxLaunchTimeoutSec = 900;

// Host-only record. Never serialise executablePath, workingDirectory or launchArgs
// to remote clients.
struct GameEntry {
    std::string id;                 // stable identifier: 1..64 chars [a-z0-9_-]
    std::string title;              // display name: 1..128 UTF-8 bytes
    std::wstring executablePath;    // absolute path to .exe on host
    std::wstring workingDirectory;  // optional; defaults to exe parent directory
    std::wstring launchArgs;        // host-configured launch arguments only
    std::wstring artworkPath;       // optional local PNG artwork (<= 64 KiB for remote catalog)
    bool remoteEnabled = true;

    // R3 launch model. All optional: absent keys keep the R2 behaviour (start `exe` directly).
    std::uint32_t steamAppId = 0;     // > 0: launch through the local Steam client (-applaunch)
    std::wstring gameExecutablePath;  // real game process image when it differs from `exe` (launcher -> game)
    std::uint32_t launchTimeoutSec = kDefaultLaunchTimeoutSec;  // Play -> first stable game window
    bool attachIfRunning = true;      // adopt an already-running verified instance instead of launching again

    [[nodiscard]] bool UsesSteam() const noexcept { return steamAppId != 0; }
};

// Sanitized projection sent to authenticated remote clients.
struct PublicGameInfo {
    std::string id;
    std::string title;
    std::vector<std::uint8_t> artworkPng;  // optional, <= kMaxPublicArtworkBytes
};

[[nodiscard]] bool IsValidGameId(std::string_view id) noexcept;
[[nodiscard]] std::string GenerateGameId(std::string_view title);
[[nodiscard]] Status ValidateExecutablePath(const std::wstring& path);
[[nodiscard]] Status ValidateGameEntry(const GameEntry& entry);

class GameLibrary {
public:
    static Result<std::filesystem::path> DefaultPath();

    [[nodiscard]] Status Load(const std::filesystem::path& path);
    [[nodiscard]] Status Save(const std::filesystem::path& path) const;

    [[nodiscard]] std::vector<GameEntry> ListAll() const;
    [[nodiscard]] std::vector<PublicGameInfo> ListAuthorizedPublic() const;

    [[nodiscard]] std::optional<GameEntry> FindById(std::string_view id) const;
    [[nodiscard]] std::optional<GameEntry> FindAuthorized(std::string_view id) const;

    [[nodiscard]] Status AddGame(GameEntry entry);
    [[nodiscard]] Status UpdateGame(GameEntry entry);
    [[nodiscard]] Status RemoveGame(std::string_view id);
    [[nodiscard]] Status SetRemoteEnabled(std::string_view id, bool enabled);

    // Validates that `id` exists, is remote-enabled, and points to a valid
    // absolute .exe path on the host.
    [[nodiscard]] Result<GameEntry> ValidateLaunchRequest(std::string_view id) const;

    [[nodiscard]] std::size_t Size() const noexcept { return games_.size(); }

private:
    std::vector<GameEntry> games_;
};

}  // namespace orbit::library
