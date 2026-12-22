#include "audio/HostAudioControl.h"

#include <windows.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>

#include <fstream>

#include "core/Log.h"
#include "platform/Win32.h"

namespace orbit::audio {

using platform::ComPtr;

namespace {

class Win32EndpointMute final : public IEndpointMute {
public:
    Result<std::wstring> DefaultRenderId() override {
        ComPtr<IMMDeviceEnumerator> e;
        ORBIT_HR(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&e)), "CoCreateInstance(MMDeviceEnumerator)");
        ComPtr<IMMDevice> d;
        ORBIT_HR(e->GetDefaultAudioEndpoint(eRender, eConsole, &d), "GetDefaultAudioEndpoint(render)");
        LPWSTR id = nullptr;
        ORBIT_HR(d->GetId(&id), "IMMDevice::GetId");
        std::wstring out(id);
        ::CoTaskMemFree(id);
        return out;
    }
    Result<bool> GetMute(const std::wstring& id) override {
        auto v = Volume(id);
        if (!v) return std::unexpected(v.error());
        BOOL m = FALSE;
        ORBIT_HR((*v)->GetMute(&m), "IAudioEndpointVolume::GetMute");
        return m != FALSE;
    }
    Status SetMute(const std::wstring& id, bool mute) override {
        auto v = Volume(id);
        if (!v) return std::unexpected(v.error());
        ORBIT_HR((*v)->SetMute(mute ? TRUE : FALSE, nullptr), "IAudioEndpointVolume::SetMute");
        return Ok();
    }

private:
    static Result<ComPtr<IAudioEndpointVolume>> Volume(const std::wstring& id) {
        ComPtr<IMMDeviceEnumerator> e;
        ORBIT_HR(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&e)), "CoCreateInstance(MMDeviceEnumerator)");
        ComPtr<IMMDevice> d;
        ORBIT_HR(e->GetDevice(id.c_str(), &d), "IMMDeviceEnumerator::GetDevice");
        ComPtr<IAudioEndpointVolume> v;
        ORBIT_HR(d->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, &v), "Activate(IAudioEndpointVolume)");
        return v;
    }
};

}  // namespace

// Another running Host (two windows, two ports) still owns its mute.
bool OwnedByAnotherHost(DWORD pid) {
    if (!pid || pid == ::GetCurrentProcessId()) return false;
    const HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[MAX_PATH]{};
    DWORD n = MAX_PATH;
    const bool ok = ::QueryFullProcessImageNameW(h, 0, path, &n);
    ::CloseHandle(h);
    return ok && std::wstring_view(path, n).ends_with(L"OrbitStreamHost.exe");
}

std::unique_ptr<IEndpointMute> CreateWin32EndpointMute() { return std::make_unique<Win32EndpointMute>(); }

std::string_view ToString(HostMuteState s) noexcept {
    switch (s) {
        case HostMuteState::Off: return "off";
        case HostMuteState::Muted: return "muted";
        case HostMuteState::AlreadyMuted: return "already-muted";
        case HostMuteState::Failed: return "failed";
    }
    return "?";
}

HostAudioControl::HostAudioControl(std::unique_ptr<IEndpointMute> endpoints, std::filesystem::path sentinel)
    : endpoints_(std::move(endpoints)), sentinel_(std::move(sentinel)) {}

HostAudioControl::~HostAudioControl() { Restore(); }

Status HostAudioControl::WriteSentinel(const std::wstring& id) const {
    std::error_code ec;
    std::filesystem::create_directories(sentinel_.parent_path(), ec);
    const std::string text = std::to_string(::GetCurrentProcessId()) + "\n" + platform::WideToUtf8(id);
    // Write-through: it must be on the disk before the endpoint is muted.
    const HANDLE h = ::CreateFileW(sentinel_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (h == INVALID_HANDLE_VALUE) return MakeError(ErrorCode::IoError, "cannot write the audio restore file");
    DWORD n = 0;
    const bool ok = ::WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &n, nullptr) && n == text.size() && ::FlushFileBuffers(h);
    ::CloseHandle(h);
    if (!ok) return MakeError(ErrorCode::IoError, "cannot write the audio restore file");
    return Ok();
}

bool HostAudioControl::RecoverAfterCrash() {
    std::lock_guard lock(mutex_);
    if (!mutedId_.empty()) return false;
    std::string text;
    {
        std::ifstream in(sentinel_, std::ios::binary);
        if (!in) return false;
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    std::error_code ec;
    const auto nl = text.find('\n');
    if (nl == std::string::npos || nl + 1 == text.size() || text.size() > 1024) {  // interrupted before anything was muted
        std::filesystem::remove(sentinel_, ec);
        return false;
    }
    if (OwnedByAnotherHost(static_cast<DWORD>(std::strtoul(text.c_str(), nullptr, 10)))) return false;
    if (auto st = endpoints_->SetMute(platform::Utf8ToWide(std::string_view(text).substr(nl + 1)), false); !st) {
        ORBIT_LOG_WARN("audio", "the playback device muted by an interrupted session is not available; will retry: {}", st.error().Describe());
        return false;  // the file stays: retried at the next start
    }
    std::filesystem::remove(sentinel_, ec);
    ORBIT_LOG_WARN("audio", "restored the Host sound left muted by an interrupted session");
    return true;
}

HostMuteState HostAudioControl::Update(bool wantMute) {
    std::lock_guard lock(mutex_);
    if (!wantMute) {
        RestoreLocked();
        return state_ = HostMuteState::Off;
    }
    const auto def = endpoints_->DefaultRenderId();
    if (!def) {
        RestoreLocked();
        return state_ = HostMuteState::Failed;
    }
    if (*def == mutedId_) return state_ = HostMuteState::Muted;
    RestoreLocked();  // the default device changed
    if (!mutedId_.empty()) return state_ = HostMuteState::Failed;  // the previous one could not be restored: one at a time
    const auto was = endpoints_->GetMute(*def);
    if (!was) return state_ = HostMuteState::Failed;
    if (*was) return state_ = HostMuteState::AlreadyMuted;
    if (auto st = WriteSentinel(*def); !st) {
        ORBIT_LOG_WARN("audio", "Host sound not muted: {}", st.error().Describe());
        return state_ = HostMuteState::Failed;
    }
    mutedId_ = *def;
    if (auto st = endpoints_->SetMute(*def, true); !st) {
        ORBIT_LOG_WARN("audio", "Host sound not muted: {}", st.error().Describe());
        RestoreLocked();
        return state_ = HostMuteState::Failed;
    }
    ORBIT_LOG_INFO("audio", "Host sound muted for this session (restored at its end)");
    return state_ = HostMuteState::Muted;
}

void HostAudioControl::RestoreLocked() {
    if (mutedId_.empty()) return;
    if (auto st = endpoints_->SetMute(mutedId_, false); !st) {
        ORBIT_LOG_WARN("audio", "could not restore the Host sound yet: {}", st.error().Describe());
        return;  // kept for the next Restore() and, through the file, for the next start
    }
    mutedId_.clear();
    std::error_code ec;
    std::filesystem::remove(sentinel_, ec);
    ORBIT_LOG_INFO("audio", "Host sound restored");
}

void HostAudioControl::Restore() {
    std::lock_guard lock(mutex_);
    RestoreLocked();
    state_ = HostMuteState::Off;
}

HostMuteState HostAudioControl::State() const {
    std::lock_guard lock(mutex_);
    return state_;
}

}  // namespace orbit::audio
