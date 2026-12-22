#pragma once

// R4.3 Host Display Resolution Matching & Safe Restoration.
//
// Design principles:
// - Physical display mode switching is DISABLED by default and authorized ONLY by local Host policy.
// - Never changes DPI, Windows scaling, monitor arrangement, primary monitor, HDR, color calibration,
//   or any unrelated display: only width/height/refresh on the single selected monitor via CDS_FULLSCREEN.
// - Before any mode switch, saves the original mode in memory AND persists a local crash-recovery
//   record so a crash/power-loss can be detected and safely recovered on next Host startup.
// - Before restoring, checks whether the user manually changed the resolution during streaming and
//   refuses to silently overwrite an intentional manual change unless force=true (emergency restore).
// - All display API calls go through IDisplayBackend so unit tests exercise every edge case without
//   ever touching the physical display.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "core/Config.h"
#include "core/Result.h"

namespace orbit::host {

enum class DisplayMatchMode : std::uint8_t {
    PreserveHost = 0,  // Default: keep physical monitor unchanged, scale captured video
    MatchClient = 1,   // Temporarily match selected Host monitor to Client's requested resolution
    Automatic = 2,     // Match when supported and aspect/resolution differs meaningfully; else preserve
};

[[nodiscard]] std::string_view ToString(DisplayMatchMode m) noexcept;
[[nodiscard]] std::optional<DisplayMatchMode> ParseDisplayMatchMode(std::string_view text) noexcept;

struct DisplayMode {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t refreshHz = 60;
    std::uint32_t bitsPerPel = 32;

    [[nodiscard]] constexpr bool Valid() const noexcept {
        return width >= 640 && height >= 480 && width <= 7680 && height <= 4320 && refreshHz >= 24 && refreshHz <= 360;
    }
    [[nodiscard]] constexpr bool SameResolution(const DisplayMode& o) const noexcept {
        return width == o.width && height == o.height;
    }
    [[nodiscard]] constexpr bool operator==(const DisplayMode&) const noexcept = default;
};

struct MonitorDescriptor {
    std::wstring deviceName;    // e.g. L"\\\\.\\DISPLAY1"
    std::wstring friendlyName;  // e.g. L"Primary Monitor (2560x1440)"
    bool primary = false;
    DisplayMode current;
    std::vector<DisplayMode> supportedModes;
};

struct DisplayPolicy {
    bool allowRemoteDisplaySwitch = false;  // Disabled by default (Phase 4 requirement)
    DisplayMatchMode mode = DisplayMatchMode::PreserveHost;
    std::uint32_t targetDisplayIndex = 0;
    std::uint32_t maxWidth = 3840;
    std::uint32_t maxHeight = 2160;
    std::uint32_t maxFps = 120;
    std::uint32_t maxBitrateKbps = 50'000;
    bool autoRestore = true;
    std::uint32_t reconnectGraceSeconds = 20;  // Bounded grace period before restoring on drop
};

struct ClientStreamRequest {
    std::uint32_t requestedWidth = 0;   // 0 = use Host default
    std::uint32_t requestedHeight = 0;  // 0 = use Host default
    std::uint32_t requestedFps = 0;     // 0 = use Host default
    std::uint32_t requestedBitrateKbps = 0;
    VideoCodec codec = VideoCodec::H264;
    bool wantHostDisplayMatch = false;
    bool adaptiveBitrate = false;
};

struct NegotiatedStreamPlan {
    std::uint32_t requestedWidth = 0;
    std::uint32_t requestedHeight = 0;
    std::uint32_t requestedFps = 0;

    std::uint32_t hostDisplayWidth = 0;
    std::uint32_t hostDisplayHeight = 0;
    std::uint32_t hostDisplayRefreshHz = 60;

    std::uint32_t encodeWidth = 1920;
    std::uint32_t encodeHeight = 1080;
    std::uint32_t encodeFps = 60;
    std::uint32_t encodeBitrateKbps = 15'000;
    VideoCodec codec = VideoCodec::H264;

    bool willSwitchHostDisplay = false;
    std::wstring targetDeviceName;
    DisplayMode targetDisplayMode;
    std::string reason;
};

struct DisplayRecoveryRecord {
    std::wstring deviceName;
    DisplayMode originalMode;
    DisplayMode appliedMode;
    std::int64_t switchedAtUnix = 0;
    std::uint32_t hostPid = 0;
};

// Serialization helpers for the local crash-recovery record.
[[nodiscard]] std::string SerializeRecoveryRecord(const DisplayRecoveryRecord& rec);
[[nodiscard]] std::optional<DisplayRecoveryRecord> ParseRecoveryRecord(std::string_view text);

// Mockable OS display backend. Real implementation uses EnumDisplayDevicesW / EnumDisplaySettingsExW /
// ChangeDisplaySettingsExW(CDS_FULLSCREEN) on the single targeted monitor only.
class IDisplayBackend {
public:
    virtual ~IDisplayBackend() = default;
    [[nodiscard]] virtual std::vector<MonitorDescriptor> EnumerateMonitors() = 0;
    [[nodiscard]] virtual std::optional<DisplayMode> GetCurrentMode(const std::wstring& deviceName) = 0;
    [[nodiscard]] virtual Status ApplyTemporaryMode(const std::wstring& deviceName, const DisplayMode& mode) = 0;
};

[[nodiscard]] std::shared_ptr<IDisplayBackend> CreateWin32DisplayBackend();

enum class RestoreOutcome : std::uint8_t {
    NotNeeded,
    Restored,
    SkippedManualChange,
    MonitorUnavailable,
    Failed,
};

struct DisplayManagerStatus {
    bool switched = false;
    bool pendingGraceRestore = false;
    std::wstring activeDevice;
    DisplayMode originalMode;
    DisplayMode appliedMode;
    std::optional<DisplayRecoveryRecord> unresolvedCrashRecovery;
};

// R4.3.2: Explicit, readback-verified Host resolution matching diagnostics.
// Never claims resolution matching succeeded merely because the API call returned Ok:
// `readbackVerified` is true ONLY when a fresh GetCurrentMode() readback confirms the OS mode.
struct DisplayMatchDiagnostics {
    std::uint32_t requestedWidth = 0;
    std::uint32_t requestedHeight = 0;
    std::uint32_t requestedFps = 0;
    DisplayMode hostOriginalMode{};
    std::uint32_t selectedDisplayIndex = 0;
    std::wstring selectedDisplayDevice;
    DisplayMode hostRequestedMode{};
    bool localAuthorizationEnabled = false;
    bool modeSupported = false;
    bool physicalSwitchAttempted = false;
    bool apiSucceeded = false;
    std::string apiResult;
    bool readbackVerified = false;
    DisplayMode actualHostModeAfter{};
    std::string restorationStatus = "none";  // none | active-switched | pending-grace | restored-verified | skipped-manual-change | monitor-unavailable | restore-failed
};

class DisplayManager {
public:
    DisplayManager(std::shared_ptr<IDisplayBackend> backend, std::filesystem::path recoveryPath = {});
    ~DisplayManager();

    DisplayManager(const DisplayManager&) = delete;
    DisplayManager& operator=(const DisplayManager&) = delete;

    // Validates Client request against Host policy, encoder limits, and actual monitor modes.
    // Never applies any physical change.
    [[nodiscard]] NegotiatedStreamPlan Negotiate(const VideoConfig& hostDefaults,
                                                 const DisplayPolicy& policy,
                                                 const ClientStreamRequest& req,
                                                 bool encoderSupportsHevc = false,
                                                 bool encoderSupportsAv1 = false) const;

    // Applies an authorized temporary display mode switch for the active streaming session.
    // Saves original mode and writes crash-recovery record before calling backend.
    [[nodiscard]] Status ApplySessionPlan(const NegotiatedStreamPlan& plan, const DisplayPolicy& policy);

    // Starts a bounded grace timer on unexpected network drop so brief reconnects do not thrash
    // the physical monitor. Call Tick(nowUs) periodically to complete restoration when grace expires.
    void BeginReconnectGrace(std::int64_t nowUs, std::uint32_t graceSeconds);
    void CancelReconnectGrace();
    [[nodiscard]] RestoreOutcome Tick(std::int64_t nowUs);

    // Restores the original display mode. If force==false and the user manually changed the
    // resolution while streaming, leaves the user's manual change intact (SkippedManualChange).
    [[nodiscard]] RestoreOutcome Restore(bool force = false);

    // Checks on Host startup whether a previous run crashed while a temporary mode was active.
    [[nodiscard]] std::optional<DisplayRecoveryRecord> LoadUnresolvedRecovery() const;
    [[nodiscard]] RestoreOutcome RecoverFromCrashRecord(bool force = false);
    void DismissCrashRecord();

    [[nodiscard]] DisplayManagerStatus StatusSnapshot() const;
    [[nodiscard]] DisplayMatchDiagnostics DiagnosticsSnapshot() const;

private:
    void WriteRecoveryFileLocked(const DisplayRecoveryRecord& rec);
    void RemoveRecoveryFileLocked();
    [[nodiscard]] RestoreOutcome RestoreLocked(bool force);

    std::shared_ptr<IDisplayBackend> backend_;
    std::filesystem::path recoveryPath_;
    mutable std::mutex mutex_;
    mutable DisplayMatchDiagnostics diag_;

    bool switched_ = false;
    std::wstring activeDevice_;
    DisplayMode originalMode_{};
    DisplayMode appliedMode_{};
    std::optional<std::int64_t> graceDeadlineUs_;
};

}  // namespace orbit::host
