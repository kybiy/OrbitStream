#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace orbit {

enum class Language : std::uint8_t {
    English = 0,
    PortugueseBr = 1,
};

enum class StrId : std::uint16_t {
    // Common
    LanguageLabel = 0,
    CopyBtn,
    CopiedBtn,
    RemoveBtn,
    CloseBtn,
    SaveBtn,
    CancelBtn,
    BrowseBtn,
    PortLabel,

    // Host window
    HostTitle,
    SectionPairing,
    InvitationLabel,
    CopyInviteBtn,
    PairingCodeLabel,
    NewCodeBtn,
    CodeExpired,
    TlsFpLabel,
    StatusLabel,
    StatusStopped,
    ResolutionLabel,
    FpsLabel,
    BitrateLabel,
    AllowLanCheck,
    EncryptTlsCheck,
    ConsentCheck,
    DesktopDiagCheck,
    AllowInputCheck,
    EmergencyStopBtn,
    SectionLibrary,
    AddGameBtn,
    EditGameBtn,
    ArtworkBtn,
    ToggleRemoteBtn,
    SectionDevices,
    RevokeRestoreBtn,
    StartHostingBtn,
    StopHostingBtn,
    DisconnectClientBtn,
    StopGameBtn,
    ForceKeyframeBtn,
    SectionStats,
    GameDlgTitleLabel,
    GameDlgArgsLabel,
    GameDlgSteamIdLabel,
    GameDlgGameExeLabel,
    GameDlgTimeoutLabel,
    GameDlgSteamDetectedFmt,

    // Consent dialog
    ConsentTitle,
    ConsentHeader,
    ConsentBodyFmt,
    ConsentAllowBtn,
    ConsentDenyBtn,

    // Client toolbar & library screen
    ClientTitle,
    HostLabel,
    CodeLabel,
    ConnectBtn,
    DisconnectBtn,
    GameLabel,
    PlayBtn,
    ReturnLibraryBtn,
    MuteBtn,
    UnmuteBtn,
    VolLabel,
    FullscreenBtn,
    ExitFullscreenBtn,
    ClientIdleHint,
    ClientLibraryHeader,
    ClientLibrarySubheader,
    ClientEmptyLibrary,
    ClientLaunchingTitle,
    ClientWaitingWindowTitle,
    ClientReturningTitle,
    ClientNoCover,

    // Categorized session errors
    ErrLaunchFailed,
    ErrWindowTimeout,
    ErrCaptureFailed,
    ErrGameExited,
    ErrGameCrashed,
    ErrAudioUnavailable,
    ErrNotAuthorized,
    ErrHostError,
    ErrNotice,

    Count
};

[[nodiscard]] Language DetectSystemLanguage() noexcept;
[[nodiscard]] std::optional<Language> ParseLanguage(std::string_view text) noexcept;
[[nodiscard]] std::string_view LanguageCode(Language lang) noexcept;
[[nodiscard]] Language CurrentLanguage() noexcept;
void SetCurrentLanguage(Language lang) noexcept;

[[nodiscard]] std::string_view Tr(StrId id, Language lang = CurrentLanguage()) noexcept;
[[nodiscard]] std::wstring TrW(StrId id, Language lang = CurrentLanguage());

}  // namespace orbit
