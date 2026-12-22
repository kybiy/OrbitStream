#pragma once

// R4 Host interface (orbit_ui). Pure UI: draws from a HostModel snapshot and reports what the
// user asked for in HostActions; HostWindow owns the server, library and devices and applies
// the actions. Executable paths and launch arguments shown here never leave the host.
#include <cstdint>
#include <optional>

#include "audio/HostAudioControl.h"
#include "update/UpdatePanel.h"
#include <string>
#include <vector>

#include "client/ClientSettings.h"
#include "core/Config.h"
#include "host/ConnectionReport.h"
#include "network/DirectController.h"
#include "host/DisplayManager.h"
#include "host/LanAddresses.h"
#include "network/Protocol.h"
#include "ui/Ui.h"

struct ID2D1Bitmap;

namespace orbit::host {

enum class HostPage : std::uint8_t { Dashboard, Library, Devices, Settings };
enum class ServerPhase : std::uint8_t { Stopped, Listening, Handshaking, Streaming };

struct HostGameView {
    std::string id;
    std::wstring title;
    bool enabled = true;
    std::uint32_t steamAppId = 0;
    ID2D1Bitmap* cover = nullptr;
    bool exeMissing = false;
    std::wstring exeName;  // file name only on the card; full paths are in the editor
};

struct HostDeviceView {
    std::string id;
    std::wstring label;
    bool revoked = false;
    bool legacy = false;  // R2 entry without a device credential
    bool connected = false;
    std::int64_t createdUnix = 0, lastSeenUnix = 0, expiresUnix = 0;
};

struct SteamAppView {
    std::uint32_t appId = 0;
    std::wstring name;
    bool alreadyAdded = false;
};

struct DisplayView {
    std::wstring name;
    std::uint32_t width = 0, height = 0;
};

struct HostModel {
    ServerPhase phase = ServerPhase::Stopped;
    HostConfig config;  // configuration the server runs (or will run) with
    std::vector<LanAddress> lanAddresses;
    std::string invitation;
    std::string code;                 // current pairing code (shown only when revealed)
    std::int64_t codeSecondsLeft = -1;  // -1: no expiry / not running
    std::int64_t codeLifetimeSeconds = 600;
    std::string fingerprintHex;
    std::wstring clientName, clientPeer;
    net::GameSessionState gameState = net::GameSessionState::Disconnected;
    std::wstring gameTitle;
    std::int64_t sessionSeconds = 0;
    bool inputAllowed = false;
    bool inputLockedByHost = false;
    bool hotkeyConflict = false;       // Ctrl+Shift+F12 belongs to another program
    bool extraHotkeyConflict = false;  // the additional shortcut does
    std::optional<net::InputDiagnosticsMsg> inputDiag;
    bool localMouseActive = false;        // R9.1: remote mouse and keyboard paused by the Host mouse now
    std::uint32_t localMousePauses = 0;   // ... and how many times since the Host started streaming
    // R6.0 virtual Xbox 360 controllers (ViGEmBus). Counters are per client session.
    bool gamepadBackendReady = false;
    std::uint8_t gamepadSlots = 0;  // bitmask of plugged virtual controllers
    std::uint32_t gamepadReceived = 0, gamepadInjected = 0, gamepadRejected = 0;
    // Live numbers (refreshed at 1 Hz while visible).
    double sentFps = 0, sentKbps = 0, rttMs = 0, captureFps = 0, encodedFps = 0, encodeMs = 0, hostLatencyMs = 0;
    double oldestQueuedAgeMs = 0, lastSendMs = 0;
    std::uint64_t slowSendCount = 0;
    std::string tlsProtocolVersion;
    std::string bottleneck = "none";
    DisplayMatchDiagnostics displayDiag;
    double clientFps = 0, clientDecodeMs = 0;
    std::uint64_t framesSent = 0, framesDropped = 0, clientDropped = 0;
    std::uint32_t sourceW = 0, sourceH = 0, streamW = 0, streamH = 0, streamFps = 0, authFailures = 0;
    double cpuPercent = 0, workingSetMiB = 0, gpuEncodePercent = 0, gpu3dPercent = 0;
    bool gpuCountersAvailable = false;
    std::wstring gpuName, encoderName = L"NVENC";
    std::vector<DisplayView> displays;
    // R9.0
    audio::HostMuteState hostMute = audio::HostMuteState::Off;
    update::UpdateView update;
    std::vector<HostGameView> games;
    std::vector<HostDeviceView> devices;
    std::vector<SteamAppView> steamApps;
    bool steamScanned = false, steamFound = false;
    std::wstring lastError;  // shown as a toast once
    // R4.2 network state (one source of truth: the window fills these from the running server).
    std::string selectedAddress;      // address chosen for LAN/VPN access (may be unavailable now)
    bool selectedAvailable = true;    // that address is on an adapter that is up
    std::string listeningOn;          // "ip:port" actually bound while hosting
    std::uint64_t codeGeneration = 0; // changes whenever the pairing code is replaced
    ConnectionReport connections;     // incoming attempts since hosting started
    net::DirectView direct;           // R8.0 Direct P2P (no VPN)
    bool directP2p = false;           // R8.0: the live session is Direct P2P
    std::size_t udpPayloadBudget = 0; // 1164 / 1380
    std::string natType;
};

// Editable copy of one library entry (the editor dialog).
struct GameDraft {
    std::string id;  // empty: new entry
    std::wstring title, exe, workDir, args, gameExe, steamAppId, timeoutSec;
    bool attachIfRunning = true;
    bool enabled = true;
    std::wstring hint;   // e.g. "Steam game detected: ..."
    std::wstring error;  // validation error from the host
};

enum class BrowseTarget : std::uint8_t { NewGame, EditorExe, EditorGameExe, EditorWorkDir, Cover };

struct HostActions {
    update::UpdatePanelActions update;  // R9.0
    bool start = false, stop = false, disconnect = false, stopGame = false, keyframe = false, newCode = false;
    bool emergencyStop = false, openLogs = false, scanSteam = false, settingsChanged = false, refreshAddresses = false;
    std::optional<bool> allowInput;
    std::optional<BrowseTarget> browse;
    std::optional<std::string> coverFor;  // with browse == Cover
    std::optional<GameDraft> saveGame;
    std::optional<std::string> editGame, removeGame, toggleGame;
    std::optional<std::uint32_t> importSteamApp;
    std::optional<std::pair<std::string, bool>> revokeDevice;  // id, revoke(true)/restore(false)
    std::optional<std::string> removeDevice;
    bool directGenerate = false, directCancel = false;  // R8.0
    std::optional<std::string> directAnswer;            // R8.0 Mode A: the Client answer token pasted by the user
    bool restartHosting = false;     // apply a network change while only listening (new pairing code)
    bool restoreDisplayNow = false;  // R4.3 local emergency action: restore original display resolution
    std::optional<bool> lockInput;   // R4.3.2 Host-controlled remote input lock (true = lock, false = unlock)
    bool focusGameWindow = false;    // R4.3.2 explicitly return foreground focus to authorized game window
};

// R4.2: the Host network diagnostics as label/value rows and as a copyable text summary. Pure and
// unit tested; they never include the pairing code or any other secret.
[[nodiscard]] std::vector<std::pair<std::wstring, std::wstring>> HostNetworkRows(const HostModel& m);
[[nodiscard]] std::wstring HostNetworkSummary(const HostModel& m);
// R6.0: "ViGEmBus pronto · 1 conectado(s)" / "ViGEmBus indisponível — teclado/mouse não afetados"; detailed adds counters.
[[nodiscard]] // R8.0: Direct P2P status line (pure, unit-tested). Never contains the token or any endpoint.
std::wstring DirectP2pStatusText(const net::DirectView& d);
std::wstring HostGamepadStatusText(const HostModel& m, bool detailed);
[[nodiscard]] std::wstring HotkeyConflictText(const HostModel& m);  // R9.1: empty when Ctrl+Shift+F12 is ours

class HostShell {
public:
    HostShell(client::ClientSettings& appearance, HostConfig& draft) : appearance_(appearance), draft_(draft) {}

    void Draw(ui::Ui& ui, const HostModel& m, HostActions& out);

    [[nodiscard]] HostPage CurrentPage() const noexcept { return page_; }
    void Navigate(HostPage p) noexcept { page_ = p; }
    // Editor dialog (the window fills it after "Add game" / Steam import / Edit).
    void OpenEditor(GameDraft d) { editor_ = std::move(d); }
    void CloseEditor() noexcept { editor_.reset(); }
    [[nodiscard]] GameDraft* Editor() noexcept { return editor_ ? &*editor_ : nullptr; }
    void ShowToast(std::wstring text, bool error, std::int64_t nowUs);
    [[nodiscard]] int SelectedAddress() const noexcept { return selectedAddress_; }
    void SetSelectedAddress(int i) noexcept { selectedAddress_ = i; }

private:
    void DrawSidebar(ui::Ui& ui, const ui::Rect& r, const HostModel& m, bool collapsed);
    void DrawDashboard(ui::Ui& ui, const ui::Rect& r, const HostModel& m, HostActions& out);
    void DrawLibrary(ui::Ui& ui, const ui::Rect& r, const HostModel& m, HostActions& out);
    void DrawDevices(ui::Ui& ui, const ui::Rect& r, const HostModel& m, HostActions& out);
    void DrawSettings(ui::Ui& ui, const ui::Rect& r, const HostModel& m, HostActions& out);
    void DrawEditor(ui::Ui& ui, const HostModel& m, HostActions& out);
    void DrawSteamImport(ui::Ui& ui, const HostModel& m, HostActions& out);
    void DrawConfirm(ui::Ui& ui, HostActions& out);
    float PageHeader(ui::Ui& ui, const ui::Rect& r, std::wstring_view title, std::wstring_view subtitle);
    float DrawInputCard(ui::Ui& ui, const ui::Rect& r, const HostModel& m, HostActions& out);
    // Everything needed to connect another computer, shown on the Dashboard (R4.1).
    float DrawConnectionCard(ui::Ui& ui, const ui::Rect& r, const HostModel& m, HostActions& out);
    // Address choice, invitation + copy and the pairing code with show/copy/new and expiry. Returns bottom.
    float DrawPairingBlock(ui::Ui& ui, float x, float y, float w, const HostModel& m, HostActions& out);

    client::ClientSettings& appearance_;
    HostConfig& draft_;
    HostPage page_ = HostPage::Dashboard;
    std::optional<GameDraft> editor_;
    bool steamOpen_ = false;
    std::wstring steamFilter_, libraryFilter_;
    struct Confirm {
        enum class Kind : std::uint8_t { RemoveGame, RemoveDevice } kind;
        std::string id;
        std::wstring name;
    };
    std::optional<Confirm> confirm_;
    bool revealCode_ = false;
    std::wstring directAnswer_;  // R8.0 Mode A: pasted Client answer
    std::int64_t copiedUntilUs_ = 0;
    std::string copiedWhat_;
    int selectedAddress_ = 0;
    std::uint64_t seenCodeGeneration_ = 0;
    std::int64_t codeNoticeUntilUs_ = 0;
    std::wstring toast_;
    bool toastError_ = false;
    std::int64_t toastUntilUs_ = 0;
    std::wstring portText_;
    bool portInit_ = false;
};

}  // namespace orbit::host
