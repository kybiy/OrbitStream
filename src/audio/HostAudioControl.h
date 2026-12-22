#pragma once

// R9.0: "Mutar som local do Host". Mutes the Host's playback endpoint while a game is streamed. The stream does not depend on
// that endpoint: it captures the game's process tree (process loopback), which still delivers PCM with the endpoint muted
// (measured with `OrbitAudioProbe --mute-test`).
// The endpoint is written to a sentinel file before it is muted and the file is removed only after it was restored: a crash
// or power loss is repaired by RecoverAfterCrash() at the next Host start. An endpoint the user had already muted is left
// alone. No driver is installed and the Windows default device is never changed.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

#include "core/Result.h"

namespace orbit::audio {

class IEndpointMute {
public:
    virtual ~IEndpointMute() = default;
    virtual Result<std::wstring> DefaultRenderId() = 0;
    virtual Result<bool> GetMute(const std::wstring& id) = 0;
    virtual Status SetMute(const std::wstring& id, bool mute) = 0;
};
// IAudioEndpointVolume. The calling thread needs COM.
[[nodiscard]] std::unique_ptr<IEndpointMute> CreateWin32EndpointMute();

enum class HostMuteState : std::uint8_t {
    Off,            // not requested
    Muted,          // muted by OrbitStream; restored at the end
    AlreadyMuted,   // the user had muted it: nothing to do, nothing to restore
    Failed,         // Windows refused
};
[[nodiscard]] std::string_view ToString(HostMuteState s) noexcept;

class HostAudioControl {
public:
    HostAudioControl(std::unique_ptr<IEndpointMute> endpoints, std::filesystem::path sentinel);
    ~HostAudioControl();  // restores
    HostAudioControl(const HostAudioControl&) = delete;
    HostAudioControl& operator=(const HostAudioControl&) = delete;

    // Repairs a mute left by a crash. True when an endpoint was restored.
    bool RecoverAfterCrash();

    // Call when a stream's capture is running and about once a second after that (follows a changed default device).
    HostMuteState Update(bool wantMute);
    void Restore();  // end of session, Host exit; idempotent
    [[nodiscard]] HostMuteState State() const;

private:
    void RestoreLocked();
    [[nodiscard]] Status WriteSentinel(const std::wstring& id) const;

    mutable std::mutex mutex_;
    std::unique_ptr<IEndpointMute> endpoints_;
    std::filesystem::path sentinel_;
    std::wstring mutedId_;  // muted by us
    HostMuteState state_ = HostMuteState::Off;
};

}  // namespace orbit::audio
