#pragma once

// R4 Client interface: sidebar shell, Home, Library (+ details), Computers, Settings,
// Diagnostics, the streaming view and the in-game overlay. Immediate-mode: Draw() reads a
// snapshot of the client state and returns what the user asked for; it never blocks and
// never touches the network.

#include <d2d1_1.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "client/ClientSettings.h"
#include "client/ConnectionError.h"
#include "network/Protocol.h"
#include "network/DirectController.h"
#include "platform/HardwareInfo.h"
#include "ui/Ui.h"
#include "update/UpdatePanel.h"

namespace orbit::client {

enum class Page : std::uint8_t { Home, Library, Details, Computers, Settings, Diagnostics, Stream };
enum class ConnPhase : std::uint8_t { Idle, Connecting, Authenticating, Connected, Reconnecting };

// R4.2: what the last connection attempt (or connection test) found, step by step. No secrets.
enum class CheckState : std::uint8_t { NotRun, Running, Ok, Failed, Skipped };
struct ConnReport {
    std::string address;
    std::uint16_t port = 0;
    CheckState tcp = CheckState::NotRun, tls = CheckState::NotRun, identity = CheckState::NotRun, pairing = CheckState::NotRun;
    std::string fingerprintShort;  // "A1B2…8F90" of the certificate presented (public)
    std::string tlsVersion;        // e.g. "TLS 1.3", "TLS 1.2", or "Plaintext (loopback)"
    bool trustedHostKnown = false; // true when pinned fingerprint came from saved trusted_hosts.conf
    bool usedDeviceCredential = false;  // true = paired credential, false = one-time pairing code
    ConnError error;               // last meaningful failure (kept even after retries)
    int attempts = 0;
    bool test = false;
    std::int64_t whenUnix = 0;
};

struct ConnectRequest {
    std::string host;  // address, or an orbit:// invitation
    std::string port;
    std::string code;
    std::string fingerprint;
    std::string friendlyName;
    bool testOnly = false;  // R4.2: TCP + TLS + identity check only, no authentication, no streaming
    bool direct = false;    // R8.0: Direct P2P (no VPN): `p2pOffer` is the Host code (OSO1-…) or, with `p2pUrl`, a room code
    std::string p2pOffer, p2pUrl;
};

struct GameView {
    std::string id;
    std::wstring title;
    ID2D1Bitmap* cover = nullptr;  // owned by the render thread's artwork cache
    int recentRank = -1;           // 0 = most recently played on this host, -1 = never
};

struct HostView {
    std::string address;
    std::uint16_t port = 0;
    std::wstring name;
    bool paired = false;          // a device credential is stored (no code needed)
    std::int64_t lastConnectedUnix = 0;
    bool current = false;         // the computer this client is connected / connecting to
    std::string fingerprintHex;
    bool direct = false;                 // R8.1: reached over Direct P2P
    std::string rendezvousUrl, room;     // R8.1: Mode B (one click, no code)
    [[nodiscard]] bool OneClickDirect() const noexcept { return direct && !rendezvousUrl.empty() && !room.empty(); }
};

// R8.1: "Aguardando o Host colar a resposta — restam 4:32", etc. Empty when nothing P2P is going on.
[[nodiscard]] std::wstring ClientP2pStatusText(const net::DirectView& d, std::int64_t nowUs);

struct LiveMetrics {
    // R7.0: client input counters of the session, kept in the ended snapshot for "Copiar relatório".
    std::uint64_t inputCaptured = 0, inputSent = 0, inputSuppressed = 0;
    double recvFps = 0, decodedFps = 0, renderFps = 0, mbps = 0, decodeMs = 0, renderMs = 0, rttMs = 0, jitterMs = 0, captureToPresentMs = 0;
    double netRttJitterMs = 0, netTransitJitterMs = 0;  // R5.1: separated network jitter
    double appQueueMs = 0;                              // R5.1: client decode-queue wait
    double pacingP50Ms = 0, pacingP95Ms = 0, pacingP99Ms = 0, pacingJitterMs = 0;  // R5.1: frame pacing
    std::uint64_t droppedFrames = 0, decodeErrors = 0;
    double audioBufferMs = 0, audioTargetMs = 0;
    std::uint64_t audioUnderruns = 0, audioDrops = 0, audioSourceGaps = 0, audioPrebufferWaits = 0, audioDriftAdjustments = 0;
    double audioTrimmedMs = 0, audioMinDepthMs = 0;     // R5.3: depth controller (crossfaded trims, window floor)
    // R5.3 media transport
    std::string transport = "TCP-TLS";
    std::size_t udpPayloadBudget = 0;  // R8.0: 1164 / 1380 B on a Direct-P2P session, 0 otherwise
    std::string natType;               // R8.0: "Cone NAT" / "NAT simétrico" while Direct P2P
    double udpLossPct = 0;
    std::uint64_t udpLostDatagrams = 0, udpIncompleteFrames = 0, udpBrokenChainDrops = 0, udpReplayRejects = 0, udpAuthFailures = 0,
                  udpFallbacks = 0, udpRecoveries = 0;  // R7.0: + re-probe recoveries
    std::string udpLastFallback = "none";
    // R5.4: why incomplete frames were given up, IDR requests, delivered frames
    std::uint64_t udpIncExpired = 0, udpIncReorder = 0, udpIncSuperseded = 0, udpIncEvicted = 0, udpMissingFrags = 0;
    std::uint64_t udpKeyRequests = 0, udpFramesDelivered = 0;
    std::uint64_t keyRequests = 0;  // R5.4.1: IDR requests this client sent in THIS session (TCP and UDP, all reasons)
    // R5.4 Stage 2: FEC / NACK recovery
    std::uint64_t udpFecRecovered = 0, udpFecRejected = 0, udpParityReceived = 0;
    std::uint64_t udpNackRequested = 0, udpNackRecovered = 0, udpNackFrames = 0;
    std::uint32_t frameW = 0, frameH = 0;
    std::uint32_t estThroughputKbps = 0;
    std::string bottleneck = "none";
    LetterboxOrigin letterboxOrigin = LetterboxOrigin::None;
    double cpuPercent = 0, workingSetMiB = 0, gpuDecodePercent = 0;
    bool valid = false;  // a stream is (or was just) running
};

struct ShellModel {
    ConnPhase phase = ConnPhase::Idle;
    std::string hostAddress;
    std::uint16_t port = 0;
    std::wstring hostName;
    bool tls = true;
    std::wstring connMessage;  // last connection result / failure (plain language)
    ConnReport conn;           // R4.2: per-step result of the last attempt or test
    net::DirectView p2p;       // R8.0 Direct P2P bootstrap (answer token, NAT, MTU budget)
    bool connMessageIsError = false;
    int reconnectAttempt = 0, reconnectMax = 0;

    net::GameSessionState gameState = net::GameSessionState::Disconnected;
    std::wstring statusDetail;
    net::SessionError statusError = net::SessionError::None;
    net::StreamConfigMsg streamConfig;
    std::vector<GameView> games;  // host catalog order (cached titles when disconnected)
    bool gamesFromCache = false;
    // R9.0
    int streamVolume = 100;
    bool streamMuted = false;
    update::UpdateView update;
    std::vector<HostView> hosts;

    bool inputEnabled = false;
    std::wstring inputReason;
    std::optional<net::InputDiagnosticsMsg> inputDiag;
    bool mouseCaptured = false;
    std::uint64_t inputCaptured = 0, inputSent = 0, inputSuppressed = 0;
    // R6.0 controllers: client side (XInput) and the Host's virtual controllers (GamepadHostStatus).
    // R7.0 Quick Overlay pill: active codec and the bitrate the Host currently encodes at (kbps).
    std::wstring codecName = L"H.264";
    std::wstring codecPath = L"H.264 (NVENC -> DXVA)";  // R7.0 diagnostics / report
    std::uint32_t liveBitrateKbps = 0;
    struct GamepadView {
        bool enabled = true;          // Settings: "Suporte a controle (XInput)"
        bool xinputAvailable = false;
        int detected = 0, forwarded = 0;
        std::uint64_t sent = 0, neutralized = 0;
        std::optional<net::GamepadHostStatusMsg> host;  // none: Host older than R6.0 or not connected
    } gamepad;

    bool fullscreen = false;
    bool hasVideo = false;  // a decoded picture is on screen
    LiveMetrics metrics;
    // R5.4.1: the last connected snapshot, kept after the session ends so "Copy report" still carries it.
    LiveMetrics lastSessionMetrics;
    net::StreamConfigMsg lastSessionConfig;

    platform::GpuCapabilities gpu;
    platform::ProfileRecommendation recommendation;
    bool softwareDecode = false;
    std::wstring decoderNote;  // why software decoding is used / decoder failure
    bool decoderAvailable = true;
    std::wstring osVersion;
    std::wstring cpuName;
    std::uint32_t displayW = 0, displayH = 0;
    std::uint32_t displayHz = 0;       // R8.1: current refresh rate of the monitor the window is on (0 = unknown)
    std::uint32_t requestedFps = 60;   // R8.1: asked for; the negotiated value is streamConfig.fps
    bool tearingSupported = false, tearingActive = false;
    bool decoderBacklog = false;       // R8.1: "Bottleneck decoder"
    std::uint32_t viewportPxW = 0, viewportPxH = 0;
};

struct ShellActions {
    update::UpdatePanelActions update;  // R9.0
    std::optional<ConnectRequest> connect;
    bool disconnect = false;
    bool closeGameAndDisconnect = false;  // R5.2: explicit authenticated close-game + disconnect
    std::optional<std::string> launchGame;
    bool stopGame = false;  // return to library
    std::optional<std::pair<std::string, std::uint16_t>> forgetHost;
    std::optional<bool> requestedFullscreen;
    bool settingsChanged = false;
    std::optional<bool> mouseCapture;
    bool copyDiagnostics = false;
    bool openLogsFolder = false;
    std::optional<std::uint32_t> quickBitrateKbps;  // R7.0 Quick Overlay preset (live, session only)
};

// R7.0 Quick Overlay: Ctrl+Alt+O is always handled by the Client (never forwarded to the Host).
[[nodiscard]] constexpr bool IsQuickOverlayChord(std::uint32_t vk, bool ctrl, bool alt, bool shift) noexcept {
    return vk == 'O' && ctrl && alt && !shift;
}
inline constexpr std::array<std::uint32_t, 5> kQuickBitratePresetsKbps{8000, 12000, 15000, 20000, 25000};
inline constexpr std::array<std::uint32_t, 5> kQuickBitratePresets120Kbps{12000, 18000, 25000, 35000, 45000};  // R8.1: >= 90 fps
[[nodiscard]] constexpr const std::array<std::uint32_t, 5>& QuickBitratePresets(std::uint32_t fps) noexcept {
    return fps >= 90 ? kQuickBitratePresets120Kbps : kQuickBitratePresetsKbps;
}

// R8.1: what the Client asks the Host for, from the settings, the hardware recommendation and the display.
[[nodiscard]] net::ClientPreferencesMsg StreamPreferences(const ClientSettings& s, const platform::ProfileRecommendation& rec,
                                                          std::uint32_t displayW, std::uint32_t displayH) noexcept;

// R8.1: tearing only where it helps: borderless fullscreen with "Frame pacing de baixa latência" on.
[[nodiscard]] constexpr bool WantTearing(bool fullscreen, bool lowLatencyPacing) noexcept { return fullscreen && lowLatencyPacing; }

// R8.1: "Monitor atual em 60 Hz — 120 FPS reduz latência, …". Empty when the display keeps up.
[[nodiscard]] std::wstring FpsAboveDisplayHint(std::uint32_t fps, std::uint32_t displayHz);

// R8.1: the Client cannot decode the stream as fast as it arrives. Reported only when sustained (2 s) and cleared after
// 3 s without symptoms, so a single slow frame or an IDR never shows it.
class DecodeBacklogDetector {
public:
    struct Sample {
        std::uint32_t fps = 60;
        double decodeMs = 0, queueMs = 0;   // averages of the last second
        double receivedFps = 0, decodedFps = 0;
        std::uint64_t drops = 0;            // cumulative decode-queue drops
    };
    bool Update(const Sample& s, std::int64_t nowUs) noexcept;
    void Reset() noexcept { *this = {}; }
    [[nodiscard]] bool Active() const noexcept { return active_; }

private:
    bool active_ = false;
    std::int64_t badSinceUs_ = 0, lastBadUs_ = 0, lastDropUs_ = 0, dropsSinceUs_ = 0;
    std::uint64_t drops_ = 0;
    bool seeded_ = false;
};

// Localized literal: English / Brazilian Portuguese side by side (both always present).
[[nodiscard]] const wchar_t* L(const wchar_t* en, const wchar_t* pt) noexcept;
// R4.2 form feedback (pure, unit tested): what the typed invitation / address points to, and whether
// the typed pairing code is complete. `ok` = the value may be submitted.
[[nodiscard]] std::wstring InvitationSummary(std::wstring_view typed, bool* ok = nullptr);
[[nodiscard]] std::wstring PairingCodeHint(std::wstring_view typed, bool* ok = nullptr);
// Connection diagnostics rows and copyable summary (address, port, steps, error; never a code or secret).
[[nodiscard]] std::vector<std::pair<std::wstring, std::wstring>> ClientConnectionRows(const ConnReport& r);
// R6.0 controller status texts for the Diagnostics page (client XInput side / Host virtual controllers).
[[nodiscard]] std::wstring ClientGamepadText(const ShellModel::GamepadView& g);
[[nodiscard]] std::wstring HostGamepadText(const ShellModel::GamepadView& g);
[[nodiscard]] std::wstring ClientConnectionSummary(const ConnReport& r);

class ClientShell {
public:
    explicit ClientShell(ClientSettings& settings) : settings_(settings) {}

    // Draws one frame. `videoVisible` is true when the caller already drew the video
    // (the shell then draws only the overlay / stream chrome on top).
    void Draw(ui::Ui& ui, const ShellModel& m, ShellActions& out);

    [[nodiscard]] Page CurrentPage() const noexcept { return page_; }
    void Navigate(Page p) noexcept { page_ = p; }
    [[nodiscard]] bool OverlayOpen() const noexcept { return overlayOpen_; }
    void ToggleOverlay() noexcept { overlayOpen_ = !overlayOpen_; }
    void CloseOverlay() noexcept { overlayOpen_ = false; }
    // R7.0 Quick Overlay (compact HUD over the stream). Opening it pauses remote input like the game menu.
    [[nodiscard]] bool QuickOverlayOpen() const noexcept { return quickOpen_; }
    void ToggleQuickOverlay() noexcept {
        quickOpen_ = !quickOpen_;
        quickConfirmClose_ = false;
        if (quickOpen_) overlayOpen_ = false;
    }
    // True when keyboard/mouse should go to the game (stream page, game playing, overlay closed).
    [[nodiscard]] bool StreamInputMode(const ShellModel& m) const noexcept;
    [[nodiscard]] static std::wstring BuildDiagnosticsText(const ShellModel& m, PresentationMode mode = PresentationMode::NativeFit);
    [[nodiscard]] static std::wstring ShortcutLabel(OverlayShortcut s);
    [[nodiscard]] static std::wstring FullscreenShortcutLabel(FullscreenShortcut s);
    [[nodiscard]] bool AutoEnteredFullscreen() const noexcept { return autoEnteredFullscreen_; }

private:
    void DrawSidebar(ui::Ui& ui, const ui::Rect& r, const ShellModel& m, ShellActions& out, bool collapsed);
    void DrawHome(ui::Ui& ui, const ui::Rect& r, const ShellModel& m, ShellActions& out);
    void DrawLibrary(ui::Ui& ui, const ui::Rect& r, const ShellModel& m, ShellActions& out);
    void DrawDetails(ui::Ui& ui, const ui::Rect& r, const ShellModel& m, ShellActions& out);
    void DrawComputers(ui::Ui& ui, const ui::Rect& r, const ShellModel& m, ShellActions& out);
    void DrawSettings(ui::Ui& ui, const ui::Rect& r, const ShellModel& m, ShellActions& out);
    void DrawDiagnostics(ui::Ui& ui, const ui::Rect& r, const ShellModel& m, ShellActions& out);
    void DrawStream(ui::Ui& ui, const ShellModel& m, ShellActions& out);
    void DrawOverlay(ui::Ui& ui, const ShellModel& m, ShellActions& out);
    void DrawQuickOverlay(ui::Ui& ui, const ShellModel& m, ShellActions& out);
    void DrawForgetModal(ui::Ui& ui, const ShellModel& m, ShellActions& out);
    float DrawGameGrid(ui::Ui& ui, const ui::Rect& r, float y, const std::vector<const GameView*>& games,
                       const ShellModel& m, ShellActions& out, std::string_view idPrefix);
    void DrawConnectionCard(ui::Ui& ui, const ui::Rect& r, const ShellModel& m, ShellActions& out);
    void DrawEmptyState(ui::Ui& ui, const ui::Rect& r, ui::Icon icon, std::wstring_view title, std::wstring_view body);
    // R4.1: shared by Home and Computers.
    float DrawHostList(ui::Ui& ui, float x, float y, float w, const ShellModel& m, ShellActions& out);
    float DrawConnectForm(ui::Ui& ui, float x, float y, float w, const ShellModel& m, ShellActions& out);
    void ConnectSaved(const HostView& h, ShellActions& out);  // R8.1: TCP-TLS, Mode B one click, or the Mode A form
    [[nodiscard]] float ConnectFormHeight(const ShellModel& m) const noexcept;
    // R9.0
public:
    void Toast(std::wstring text, bool error, std::int64_t nowUs);
private:
    float PageHeader(ui::Ui& ui, const ui::Rect& r, std::wstring_view title, std::wstring_view subtitle);

    ClientSettings& settings_;
    Page page_ = Page::Home;
    Page pageBeforeStream_ = Page::Library;
    std::string selectedGame_;
    std::wstring search_;
    int sort_ = 0;  // 0 = A-Z, 1 = recently played
    bool overlayOpen_ = false;
    bool quickOpen_ = false;          // R7.0 Quick Overlay
    bool quickConfirmClose_ = false;
    bool confirmCloseGame_ = false;  // R5.2: lightweight two-step confirmation for Disconnect & Close Game
    bool autoEnteredFullscreen_ = false;
    net::GameSessionState lastGameState_ = net::GameSessionState::Disconnected;
    ConnPhase lastPhase_ = ConnPhase::Idle;
    net::InputState lastInputState_ = net::InputState::Disabled;
    // Add-computer form.
    std::wstring invite_, code_, friendly_, advHost_, advPort_, advFp_;
    bool advancedOpen_ = false;
    bool directMode_ = false;  // R8.0: Direct P2P (no VPN) instead of IP / LAN / Tailscale
    std::wstring p2pOffer_, p2pUrl_;
    bool detailsOpen_ = false;  // R4.2: technical details of the last connection failure
    std::optional<std::pair<std::string, std::uint16_t>> confirmForget_;
    std::wstring toast_;
    bool toastError_ = false;
    std::int64_t toastUntilUs_ = 0;
    std::int64_t streamHintUntilUs_ = 0;
};

}  // namespace orbit::client
