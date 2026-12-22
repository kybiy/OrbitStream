#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"

namespace orbit::host {

// Values read from a Steam `appmanifest_<appid>.acf` (Valve KeyValues text).
struct SteamAppManifest {
    std::uint32_t appId = 0;
    std::string name;
    std::string installDir;  // folder name under steamapps\common
    std::string buildId;
};

// Pure parser: reads the top-level "appid", "name", "installdir", "buildid" keys.
[[nodiscard]] Result<SteamAppManifest> ParseSteamAppManifest(std::string_view text);

// For an executable under <library>\steamapps\common\<installdir>\..., returns the
// steamapps directory and the install folder name; nullopt when not a Steam path.
struct SteamPathInfo {
    std::filesystem::path steamappsDir;
    std::wstring installDir;
};
[[nodiscard]] std::optional<SteamPathInfo> SplitSteamPath(const std::filesystem::path& exePath);

// Finds the manifest whose installdir owns `exePath` (used to suggest an AppID in the Host UI).
[[nodiscard]] Result<SteamAppManifest> DetectSteamApp(const std::filesystem::path& exePath);

// Verifies that `appId`'s local manifest exists next to `exePath` and owns its install folder.
// An AppID that does not belong to the configured executable is refused.
[[nodiscard]] Result<SteamAppManifest> VerifySteamAppForExecutable(std::uint32_t appId, const std::filesystem::path& exePath);

// Locates steam.exe from HKCU\Software\Valve\Steam (SteamExe / SteamPath). Never launches anything.
[[nodiscard]] Result<std::filesystem::path> FindSteamExecutable();

}  // namespace orbit::host

namespace orbit::host {

// ---- R4: guided Steam import (read-only: reads Steam's own library files, launches nothing) ----

struct InstalledSteamApp {
    SteamAppManifest manifest;
    std::filesystem::path installPath;  // <library>\steamapps\common\<installdir>
};

// Pure parser for libraryfolders.vdf: every "path" value (backslashes unescaped).
[[nodiscard]] std::vector<std::filesystem::path> ParseSteamLibraryFolders(std::string_view vdfText);
// Installed apps of every Steam library on this PC, sorted by name. Steam tools/redistributables
// (Steamworks Common Redistributables, Proton/SteamVR runtimes) are left out.
[[nodiscard]] std::vector<InstalledSteamApp> ListInstalledSteamApps();
// Likely game executables inside an install folder (depth <= 3), most likely first: crash
// reporters, installers, redistributables and anti-cheat services are excluded.
[[nodiscard]] std::vector<std::filesystem::path> SuggestGameExecutables(const std::filesystem::path& installPath,
                                                                        std::size_t maxResults = 6);
// True for helper executables that are never the game itself (pure; unit tested).
[[nodiscard]] bool IsHelperExecutableName(std::wstring_view fileName);

}  // namespace orbit::host
