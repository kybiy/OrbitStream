#pragma once

#include <filesystem>

#include "core/Config.h"
#include "security/Crypto.h"

namespace orbit::host {

// Runs the native Win32 control panel for OrbitStreamHost. Returns process exit code.
[[nodiscard]] int RunHostWindow(HostConfig initialConfig, security::SessionCode sessionCode,
                                std::filesystem::path gamesLibraryPath);

// Applies host_settings.conf (saved by the Host window) to `config`; invalid files are ignored.
void ApplySavedHostSettings(HostConfig& config, std::string* invitationAddress = nullptr);
// Page shown when the window opens (0 dashboard, 1 library, 2 devices, 3 settings); for --page.
void SetHostStartPage(int page);

}  // namespace orbit::host
