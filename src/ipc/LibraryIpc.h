#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace orbit::ipc {

// Versioned local IPC contract prepared for future integration with GameOrbit.
// Neither OrbitStream nor GameOrbit accesses the other's internal storage:
// GameOrbit exports authorised game metadata over this local named pipe only.
inline constexpr std::wstring_view kPipeName = L"\\\\.\\pipe\\OrbitStream.Library.v1";
inline constexpr std::uint32_t kIpcProtocolVersion = 1;
inline constexpr std::size_t kMaxIpcPayloadBytes = 256 * 1024;

enum class IpcCommand : std::uint8_t {
    Ping = 1,
    GetHostStatus = 2,
    SyncAuthorisedGames = 3,  // GameOrbit -> OrbitStream explicit library import
};

struct IpcGameDescriptor {
    std::string externalId;
    std::string title;
    std::string executablePathUtf8;
    std::string workingDirUtf8;
    std::string launchArgsUtf8;
    std::string artworkPathUtf8;
    bool remoteEnabled = false;  // must remain false unless explicitly enabled in OrbitStream
};

}  // namespace orbit::ipc
