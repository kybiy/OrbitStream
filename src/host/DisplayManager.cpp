#include "host/DisplayManager.h"

#include <windows.h>

#include <algorithm>
#include <charconv>
#include <ctime>
#include <format>
#include <fstream>
#include <set>
#include <sstream>
#include <tuple>

#include "core/Geometry.h"
#include "core/Log.h"
#include "platform/Win32.h"

namespace orbit::host {
namespace {

std::optional<std::uint32_t> ParseU32(std::string_view v) {
    std::uint32_t out = 0;
    const auto r = std::from_chars(v.data(), v.data() + v.size(), out);
    if (r.ec != std::errc{} || r.ptr != v.data() + v.size()) return std::nullopt;
    return out;
}

std::optional<std::int64_t> ParseI64(std::string_view v) {
    std::int64_t out = 0;
    const auto r = std::from_chars(v.data(), v.data() + v.size(), out);
    if (r.ec != std::errc{} || r.ptr != v.data() + v.size()) return std::nullopt;
    return out;
}

std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

std::optional<DisplayMode> FindBestSupportedMode(const MonitorDescriptor& mon, std::uint32_t w, std::uint32_t h,
                                                 std::uint32_t desiredFps) {
    const DisplayMode* best = nullptr;
    for (const auto& m : mon.supportedModes) {
        if (m.width != w || m.height != h) continue;
        if (!best) {
            best = &m;
            continue;
        }
        // Prefer refresh rate >= desiredFps and closest to desiredFps (or exact multiple).
        const bool curCovers = m.refreshHz >= desiredFps;
        const bool bestCovers = best->refreshHz >= desiredFps;
        if (curCovers && !bestCovers) {
            best = &m;
        } else if (curCovers == bestCovers) {
            const auto dCur = m.refreshHz >= desiredFps ? (m.refreshHz - desiredFps) : (desiredFps - m.refreshHz);
            const auto dBest = best->refreshHz >= desiredFps ? (best->refreshHz - desiredFps) : (desiredFps - best->refreshHz);
            if (dCur < dBest || (dCur == dBest && m.refreshHz > best->refreshHz)) best = &m;
        }
    }
    if (!best) return std::nullopt;
    return *best;
}

class Win32DisplayBackend final : public IDisplayBackend {
public:
    std::vector<MonitorDescriptor> EnumerateMonitors() override {
        std::vector<MonitorDescriptor> out;
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof(dd);
        for (DWORD idx = 0; ::EnumDisplayDevicesW(nullptr, idx, &dd, 0); ++idx) {
            if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
            MonitorDescriptor mon;
            mon.deviceName = dd.DeviceName;
            mon.primary = (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;

            DISPLAY_DEVICEW monDev{};
            monDev.cb = sizeof(monDev);
            if (::EnumDisplayDevicesW(dd.DeviceName, 0, &monDev, 0) && monDev.DeviceString[0] != L'\0') {
                mon.friendlyName = monDev.DeviceString;
            } else {
                mon.friendlyName = dd.DeviceString;
            }

            if (auto cur = GetCurrentMode(mon.deviceName)) mon.current = *cur;

            std::set<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> seen;
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            for (DWORD m = 0; ::EnumDisplaySettingsExW(mon.deviceName.c_str(), m, &dm, 0); ++m) {
                if (dm.dmBitsPerPel < 32 || dm.dmPelsWidth < 640 || dm.dmPelsHeight < 480) continue;
                const std::uint32_t hz = dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 60u;
                if (seen.emplace(dm.dmPelsWidth, dm.dmPelsHeight, hz).second) {
                    mon.supportedModes.push_back({dm.dmPelsWidth, dm.dmPelsHeight, hz, dm.dmBitsPerPel});
                }
            }
            out.push_back(std::move(mon));
        }
        return out;
    }

    std::optional<DisplayMode> GetCurrentMode(const std::wstring& deviceName) override {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (!::EnumDisplaySettingsExW(deviceName.empty() ? nullptr : deviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm, 0)) {
            return std::nullopt;
        }
        return DisplayMode{dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 60u,
                           dm.dmBitsPerPel};
    }

    Status ApplyTemporaryMode(const std::wstring& deviceName, const DisplayMode& mode) override {
        if (deviceName.empty() || !mode.Valid()) {
            return MakeError(ErrorCode::InvalidArgument, "invalid display device or mode");
        }
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        // Only change resolution and refresh rate on this single monitor.
        // Never touch position, primary flag, DPI, scaling, HDR, or color profile.
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
        dm.dmPelsWidth = mode.width;
        dm.dmPelsHeight = mode.height;
        dm.dmDisplayFrequency = mode.refreshHz;

        // First validate with CDS_TEST before touching the physical display.
        const LONG testRc = ::ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr, CDS_TEST, nullptr);
        if (testRc != DISP_CHANGE_SUCCESSFUL) {
            return MakeError(ErrorCode::InvalidArgument,
                             std::format("display mode {}x{}@{}Hz rejected by Windows (CDS_TEST={})", mode.width, mode.height,
                                         mode.refreshHz, testRc),
                             testRc);
        }
        // CDS_FULLSCREEN applies temporarily without updating the user's persisted registry settings.
        const LONG rc = ::ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr, CDS_FULLSCREEN, nullptr);
        if (rc != DISP_CHANGE_SUCCESSFUL) {
            return MakeError(ErrorCode::IoError,
                             std::format("ChangeDisplaySettingsExW failed for {}x{}@{}Hz (rc={})", mode.width, mode.height,
                                         mode.refreshHz, rc),
                             rc);
        }
        return Ok();
    }
};

}  // namespace

std::string_view ToString(DisplayMatchMode m) noexcept {
    switch (m) {
        case DisplayMatchMode::PreserveHost: return "preserve-host";
        case DisplayMatchMode::MatchClient: return "match-client";
        case DisplayMatchMode::Automatic: return "automatic";
    }
    return "preserve-host";
}

std::optional<DisplayMatchMode> ParseDisplayMatchMode(std::string_view text) noexcept {
    if (text == "preserve-host" || text == "preserve") return DisplayMatchMode::PreserveHost;
    if (text == "match-client" || text == "match") return DisplayMatchMode::MatchClient;
    if (text == "automatic" || text == "auto") return DisplayMatchMode::Automatic;
    return std::nullopt;
}

std::string SerializeRecoveryRecord(const DisplayRecoveryRecord& rec) {
    return std::format(
        "# OrbitStream Host temporary display switch recovery record\n"
        "device = {}\n"
        "orig_width = {}\n"
        "orig_height = {}\n"
        "orig_refresh = {}\n"
        "orig_bpp = {}\n"
        "applied_width = {}\n"
        "applied_height = {}\n"
        "applied_refresh = {}\n"
        "applied_bpp = {}\n"
        "switched_at = {}\n"
        "host_pid = {}\n",
        platform::WideToUtf8(rec.deviceName), rec.originalMode.width, rec.originalMode.height, rec.originalMode.refreshHz,
        rec.originalMode.bitsPerPel, rec.appliedMode.width, rec.appliedMode.height, rec.appliedMode.refreshHz,
        rec.appliedMode.bitsPerPel, rec.switchedAtUnix, rec.hostPid);
}

std::optional<DisplayRecoveryRecord> ParseRecoveryRecord(std::string_view text) {
    DisplayRecoveryRecord rec;
    bool hasDevice = false;
    while (!text.empty()) {
        const auto nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        line = Trim(line);
        if (line.empty() || line.front() == '#') continue;
        const auto eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const auto k = Trim(line.substr(0, eq));
        const auto v = Trim(line.substr(eq + 1));
        if (k == "device") {
            rec.deviceName = platform::Utf8ToWide(v);
            hasDevice = !rec.deviceName.empty();
        } else if (k == "orig_width") {
            if (auto n = ParseU32(v)) rec.originalMode.width = *n;
        } else if (k == "orig_height") {
            if (auto n = ParseU32(v)) rec.originalMode.height = *n;
        } else if (k == "orig_refresh") {
            if (auto n = ParseU32(v)) rec.originalMode.refreshHz = *n;
        } else if (k == "orig_bpp") {
            if (auto n = ParseU32(v)) rec.originalMode.bitsPerPel = *n;
        } else if (k == "applied_width") {
            if (auto n = ParseU32(v)) rec.appliedMode.width = *n;
        } else if (k == "applied_height") {
            if (auto n = ParseU32(v)) rec.appliedMode.height = *n;
        } else if (k == "applied_refresh") {
            if (auto n = ParseU32(v)) rec.appliedMode.refreshHz = *n;
        } else if (k == "applied_bpp") {
            if (auto n = ParseU32(v)) rec.appliedMode.bitsPerPel = *n;
        } else if (k == "switched_at") {
            if (auto n = ParseI64(v)) rec.switchedAtUnix = *n;
        } else if (k == "host_pid") {
            if (auto n = ParseU32(v)) rec.hostPid = *n;
        }
    }
    if (!hasDevice || !rec.originalMode.Valid() || !rec.appliedMode.Valid()) return std::nullopt;
    return rec;
}

std::shared_ptr<IDisplayBackend> CreateWin32DisplayBackend() { return std::make_shared<Win32DisplayBackend>(); }

DisplayManager::DisplayManager(std::shared_ptr<IDisplayBackend> backend, std::filesystem::path recoveryPath)
    : backend_(std::move(backend)), recoveryPath_(std::move(recoveryPath)) {}

DisplayManager::~DisplayManager() {
    // Best-effort restore on normal destructor exit.
    (void)Restore(false);
}

NegotiatedStreamPlan DisplayManager::Negotiate(const VideoConfig& hostDefaults, const DisplayPolicy& policy,
                                               const ClientStreamRequest& req, bool encoderSupportsHevc,
                                               bool encoderSupportsAv1) const {
    NegotiatedStreamPlan plan;
    plan.requestedWidth = req.requestedWidth ? req.requestedWidth : hostDefaults.width;
    plan.requestedHeight = req.requestedHeight ? req.requestedHeight : hostDefaults.height;
    plan.requestedFps = req.requestedFps ? req.requestedFps : hostDefaults.fps;

    // Validate codec against Host encoder capabilities; H.264 is always the reliable fallback.
    if (req.codec == VideoCodec::HEVC && encoderSupportsHevc) plan.codec = VideoCodec::HEVC;
    else if (req.codec == VideoCodec::AV1 && encoderSupportsAv1) plan.codec = VideoCodec::AV1;
    else plan.codec = VideoCodec::H264;

    // Clamp requested resolution, FPS, and bitrate to Host policy limits and valid even encoder sizes.
    const std::uint32_t capW = std::clamp(policy.maxWidth, 640u, 7680u);
    const std::uint32_t capH = std::clamp(policy.maxHeight, 360u, 4320u);
    const std::uint32_t capFps = std::clamp(policy.maxFps, 24u, 240u);
    const std::uint32_t capKbps = std::clamp(policy.maxBitrateKbps, 1000u, 150'000u);

    std::uint32_t reqW = std::clamp(plan.requestedWidth, 640u, capW) & ~1u;
    std::uint32_t reqH = std::clamp(plan.requestedHeight, 360u, capH) & ~1u;
    std::uint32_t reqFps = std::clamp(plan.requestedFps, 24u, capFps);
    std::uint32_t reqKbps = req.requestedBitrateKbps ? std::clamp(req.requestedBitrateKbps, 1000u, capKbps)
                                                     : std::min(hostDefaults.bitrateKbps, capKbps);

    plan.encodeWidth = reqW;
    plan.encodeHeight = reqH;
    plan.encodeFps = reqFps;
    plan.encodeBitrateKbps = reqKbps;

    const auto monitors = backend_ ? backend_->EnumerateMonitors() : std::vector<MonitorDescriptor>{};
    const MonitorDescriptor* mon = nullptr;
    std::size_t selectedIdx = 0;
    if (!monitors.empty()) {
        selectedIdx = policy.targetDisplayIndex < monitors.size() ? policy.targetDisplayIndex : 0;
        mon = &monitors[selectedIdx];
        plan.hostDisplayWidth = mon->current.width;
        plan.hostDisplayHeight = mon->current.height;
        plan.hostDisplayRefreshHz = mon->current.refreshHz;
        plan.targetDeviceName = mon->deviceName;
    }

    auto recordNegDiag = [&](bool supported, const DisplayMode& reqMode) {
        std::lock_guard lock(mutex_);
        diag_.requestedWidth = plan.requestedWidth;
        diag_.requestedHeight = plan.requestedHeight;
        diag_.requestedFps = plan.requestedFps;
        diag_.selectedDisplayIndex = static_cast<std::uint32_t>(selectedIdx);
        diag_.selectedDisplayDevice = mon ? mon->deviceName : std::wstring{};
        if (mon && !switched_) diag_.hostOriginalMode = mon->current;
        diag_.hostRequestedMode = reqMode;
        diag_.localAuthorizationEnabled = policy.allowRemoteDisplaySwitch;
        diag_.modeSupported = supported;
        diag_.physicalSwitchAttempted = false;
        diag_.apiSucceeded = false;
        diag_.apiResult = plan.reason;
        diag_.readbackVerified = false;
        diag_.actualHostModeAfter = mon ? mon->current : DisplayMode{};
    };

    if (!mon) {
        plan.reason = "no Host monitor enumerated; preserving display and encoding at requested size";
        recordNegDiag(false, {});
        return plan;
    }

    const auto supportedCandidate = FindBestSupportedMode(*mon, reqW, reqH, reqFps);
    const bool modeSupported = supportedCandidate.has_value();

    const bool wantSwitch =
        policy.allowRemoteDisplaySwitch && req.wantHostDisplayMatch &&
        (policy.mode == DisplayMatchMode::MatchClient ||
         (policy.mode == DisplayMatchMode::Automatic &&
          (mon->current.width != reqW || mon->current.height != reqH)));

    if (!wantSwitch) {
        if (!policy.allowRemoteDisplaySwitch && req.wantHostDisplayMatch) {
            plan.reason = "Host display switching is disabled by local Host policy; scaling video instead";
        } else if (mon->current.width == reqW && mon->current.height == reqH) {
            plan.reason = "Host display already matches requested resolution";
        } else {
            plan.reason = "preserving Host display resolution and scaling encoded stream";
        }
        recordNegDiag(modeSupported, supportedCandidate.value_or(DisplayMode{reqW, reqH, reqFps, 32}));
        return plan;
    }

    if (mon->current.width == reqW && mon->current.height == reqH) {
        plan.reason = "Host display already at requested resolution";
        recordNegDiag(true, mon->current);
        return plan;
    }

    if (supportedCandidate) {
        plan.willSwitchHostDisplay = true;
        plan.targetDisplayMode = *supportedCandidate;
        plan.hostDisplayWidth = supportedCandidate->width;
        plan.hostDisplayHeight = supportedCandidate->height;
        plan.hostDisplayRefreshHz = supportedCandidate->refreshHz;
        plan.reason = std::format("matching Host display to {}x{}@{}Hz", supportedCandidate->width, supportedCandidate->height,
                                  supportedCandidate->refreshHz);
        recordNegDiag(true, *supportedCandidate);
        return plan;
    }

    plan.reason = std::format("requested {}x{} is not a supported mode on target Host monitor; preserving {}x{} and scaling",
                              reqW, reqH, mon->current.width, mon->current.height);
    recordNegDiag(false, DisplayMode{reqW, reqH, reqFps, 32});
    return plan;
}

Status DisplayManager::ApplySessionPlan(const NegotiatedStreamPlan& plan, const DisplayPolicy& policy) {
    std::lock_guard lock(mutex_);
    graceDeadlineUs_.reset();
    if (!plan.willSwitchHostDisplay) return Ok();
    if (!policy.allowRemoteDisplaySwitch) {
        return MakeError(ErrorCode::PermissionDenied, "Host display resolution switching is disabled by local policy");
    }
    if (!backend_ || plan.targetDeviceName.empty() || !plan.targetDisplayMode.Valid()) {
        return MakeError(ErrorCode::InvalidArgument, "invalid display switch plan");
    }

    // If already switched to the exact same monitor and mode, nothing to do.
    if (switched_ && activeDevice_ == plan.targetDeviceName && appliedMode_ == plan.targetDisplayMode) {
        return Ok();
    }
    // If switched on another monitor or mode, restore first to keep original state clean.
    if (switched_ && activeDevice_ != plan.targetDeviceName) {
        (void)RestoreLocked(false);
    }

    DisplayMode orig = originalMode_;
    if (!switched_) {
        auto cur = backend_->GetCurrentMode(plan.targetDeviceName);
        if (!cur || !cur->Valid()) {
            return MakeError(ErrorCode::Unavailable, "could not query current Host display mode before switching");
        }
        orig = *cur;
    }

    // Persist recovery record BEFORE invoking the OS display change so even an immediate crash leaves a record.
    DisplayRecoveryRecord rec;
    rec.deviceName = plan.targetDeviceName;
    rec.originalMode = orig;
    rec.appliedMode = plan.targetDisplayMode;
    rec.switchedAtUnix = static_cast<std::int64_t>(std::time(nullptr));
    rec.hostPid = ::GetCurrentProcessId();
    WriteRecoveryFileLocked(rec);

    diag_.physicalSwitchAttempted = true;
    diag_.hostOriginalMode = orig;
    diag_.hostRequestedMode = plan.targetDisplayMode;

    auto st = backend_->ApplyTemporaryMode(plan.targetDeviceName, plan.targetDisplayMode);
    if (!st) {
        if (!switched_) RemoveRecoveryFileLocked();
        diag_.apiSucceeded = false;
        diag_.apiResult = st.error().Describe();
        diag_.readbackVerified = false;
        if (auto after = backend_->GetCurrentMode(plan.targetDeviceName)) diag_.actualHostModeAfter = *after;
        ORBIT_LOG_WARN("display", "temporary display switch failed: {}", st.error().Describe());
        return st;
    }

    diag_.apiSucceeded = true;
    // Read back the actual display configuration from the OS instead of trusting API return 0 blindly.
    const auto readback = backend_->GetCurrentMode(plan.targetDeviceName);
    diag_.actualHostModeAfter = readback.value_or(DisplayMode{});
    diag_.readbackVerified = readback && *readback == plan.targetDisplayMode;
    diag_.apiResult = diag_.readbackVerified
                          ? std::format("verified {}x{}@{}Hz via OS readback", readback->width, readback->height, readback->refreshHz)
                          : std::format("API returned Ok but OS readback reported {}x{}@{}Hz",
                                        diag_.actualHostModeAfter.width, diag_.actualHostModeAfter.height,
                                        diag_.actualHostModeAfter.refreshHz);

    switched_ = true;
    activeDevice_ = plan.targetDeviceName;
    originalMode_ = orig;
    appliedMode_ = readback.value_or(plan.targetDisplayMode);
    diag_.restorationStatus = "active-switched";
    if (!diag_.readbackVerified) {
        ORBIT_LOG_WARN("display", "display switch readback mismatch on {}: requested {}x{}@{}Hz, OS reports {}x{}@{}Hz",
                       platform::WideToUtf8(activeDevice_), plan.targetDisplayMode.width, plan.targetDisplayMode.height,
                       plan.targetDisplayMode.refreshHz, diag_.actualHostModeAfter.width, diag_.actualHostModeAfter.height,
                       diag_.actualHostModeAfter.refreshHz);
    } else {
        ORBIT_LOG_INFO("display", "temporarily switched {} from {}x{}@{}Hz to {}x{}@{}Hz (readback verified)",
                       platform::WideToUtf8(activeDevice_), originalMode_.width, originalMode_.height, originalMode_.refreshHz,
                       appliedMode_.width, appliedMode_.height, appliedMode_.refreshHz);
    }
    return Ok();
}

void DisplayManager::BeginReconnectGrace(std::int64_t nowUs, std::uint32_t graceSeconds) {
    std::lock_guard lock(mutex_);
    if (!switched_) return;
    const std::uint32_t bounded = std::clamp(graceSeconds, 0u, 120u);
    graceDeadlineUs_ = nowUs + static_cast<std::int64_t>(bounded) * 1'000'000;
    diag_.restorationStatus = "pending-grace";
}

void DisplayManager::CancelReconnectGrace() {
    std::lock_guard lock(mutex_);
    graceDeadlineUs_.reset();
    if (switched_) diag_.restorationStatus = "active-switched";
}

RestoreOutcome DisplayManager::Tick(std::int64_t nowUs) {
    std::lock_guard lock(mutex_);
    if (!switched_ || !graceDeadlineUs_) return RestoreOutcome::NotNeeded;
    if (nowUs < *graceDeadlineUs_) return RestoreOutcome::NotNeeded;
    graceDeadlineUs_.reset();
    return RestoreLocked(false);
}

RestoreOutcome DisplayManager::Restore(bool force) {
    std::lock_guard lock(mutex_);
    graceDeadlineUs_.reset();
    return RestoreLocked(force);
}

RestoreOutcome DisplayManager::RestoreLocked(bool force) {
    if (!switched_) return RestoreOutcome::NotNeeded;
    if (!backend_) {
        switched_ = false;
        RemoveRecoveryFileLocked();
        return RestoreOutcome::Failed;
    }

    const auto current = backend_->GetCurrentMode(activeDevice_);
    if (!current) {
        ORBIT_LOG_WARN("display", "target monitor {} is no longer available during restore",
                       platform::WideToUtf8(activeDevice_));
        switched_ = false;
        diag_.restorationStatus = "monitor-unavailable";
        RemoveRecoveryFileLocked();
        return RestoreOutcome::MonitorUnavailable;
    }

    // Do not blindly overwrite an intentional manual display change made by the user during streaming.
    if (!force && *current != appliedMode_) {
        ORBIT_LOG_INFO("display", "skipping auto-restore on {}: current {}x{} differs from applied {}x{} (manual change detected)",
                       platform::WideToUtf8(activeDevice_), current->width, current->height, appliedMode_.width,
                       appliedMode_.height);
        switched_ = false;
        diag_.actualHostModeAfter = *current;
        diag_.restorationStatus = "skipped-manual-change";
        RemoveRecoveryFileLocked();
        return RestoreOutcome::SkippedManualChange;
    }

    auto st = backend_->ApplyTemporaryMode(activeDevice_, originalMode_);
    if (!st) {
        ORBIT_LOG_ERROR("display", "failed to restore {} to {}x{}@{}Hz: {}", platform::WideToUtf8(activeDevice_),
                        originalMode_.width, originalMode_.height, originalMode_.refreshHz, st.error().Describe());
        diag_.restorationStatus = "restore-failed";
        return RestoreOutcome::Failed;
    }

    const auto restoredReadback = backend_->GetCurrentMode(activeDevice_);
    if (restoredReadback) diag_.actualHostModeAfter = *restoredReadback;
    const bool restoreVerified = restoredReadback && *restoredReadback == originalMode_;
    diag_.restorationStatus = restoreVerified ? "restored-verified" : "restore-failed";
    ORBIT_LOG_INFO("display", "restored {} to {}x{}@{}Hz (readback={})", platform::WideToUtf8(activeDevice_), originalMode_.width,
                   originalMode_.height, originalMode_.refreshHz, restoreVerified ? "verified" : "mismatch");
    if (!restoreVerified) return RestoreOutcome::Failed;
    switched_ = false;
    activeDevice_.clear();
    RemoveRecoveryFileLocked();
    return RestoreOutcome::Restored;
}

std::optional<DisplayRecoveryRecord> DisplayManager::LoadUnresolvedRecovery() const {
    if (recoveryPath_.empty()) return std::nullopt;
    std::ifstream in(recoveryPath_, std::ios::binary);
    if (!in) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    return ParseRecoveryRecord(ss.str());
}

RestoreOutcome DisplayManager::RecoverFromCrashRecord(bool force) {
    std::lock_guard lock(mutex_);
    auto rec = LoadUnresolvedRecovery();
    if (!rec) return RestoreOutcome::NotNeeded;
    if (!backend_) return RestoreOutcome::Failed;

    const auto cur = backend_->GetCurrentMode(rec->deviceName);
    if (!cur) {
        RemoveRecoveryFileLocked();
        return RestoreOutcome::MonitorUnavailable;
    }
    if (!force && *cur != rec->appliedMode) {
        RemoveRecoveryFileLocked();
        return RestoreOutcome::SkippedManualChange;
    }
    auto st = backend_->ApplyTemporaryMode(rec->deviceName, rec->originalMode);
    if (!st) return RestoreOutcome::Failed;
    auto actual = backend_->GetCurrentMode(rec->deviceName);
    if (!actual || *actual != rec->originalMode) return RestoreOutcome::Failed;
    RemoveRecoveryFileLocked();
    return RestoreOutcome::Restored;
}

void DisplayManager::DismissCrashRecord() {
    std::lock_guard lock(mutex_);
    RemoveRecoveryFileLocked();
}

DisplayManagerStatus DisplayManager::StatusSnapshot() const {
    std::lock_guard lock(mutex_);
    DisplayManagerStatus s;
    s.switched = switched_;
    s.pendingGraceRestore = graceDeadlineUs_.has_value();
    s.activeDevice = activeDevice_;
    s.originalMode = originalMode_;
    s.appliedMode = appliedMode_;
    if (!switched_) s.unresolvedCrashRecovery = LoadUnresolvedRecovery();
    return s;
}

DisplayMatchDiagnostics DisplayManager::DiagnosticsSnapshot() const {
    std::lock_guard lock(mutex_);
    return diag_;
}

void DisplayManager::WriteRecoveryFileLocked(const DisplayRecoveryRecord& rec) {
    if (recoveryPath_.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(recoveryPath_.parent_path(), ec);
    std::ofstream out(recoveryPath_, std::ios::binary | std::ios::trunc);
    if (out) out << SerializeRecoveryRecord(rec);
}

void DisplayManager::RemoveRecoveryFileLocked() {
    if (recoveryPath_.empty()) return;
    std::error_code ec;
    std::filesystem::remove(recoveryPath_, ec);
}

}  // namespace orbit::host
