#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>

#include "audio/HostAudioControl.h"
#include "audio/OpusCodec.h"
#include "audio/ProcessLoopback.h"
#include "core/CodecNegotiation.h"
#include "core/Config.h"
#include "host/CaptureEncodePipeline.h"
#include "host/DisplayManager.h"
#include "host/GameLauncher.h"
#include "host/LocalInputPriority.h"
#include "host/StreamServer.h"
#include "input/InputInjector.h"
#include "library/GameLibrary.h"
#include "network/AdaptiveBitrate.h"

namespace orbit::host {

// Why a game session ended. Logged as one "[session] END" line so the game, the
// session, the host and the client terminating can be told apart in host.log.
enum class SessionEndReason : std::uint8_t {
    GameExited,          // tracked process tree ended (normal exit code)
    GameCrashed,         // tracked game image ended with an NTSTATUS failure code
    GameExitedBeforeWindow,
    WindowTimeout,       // no stable capturable window within launch_timeout
    LaunchFailed,
    CaptureFailed,
    StoppedByClient,              // Return to Library
    ClosedAndDisconnectedByClient,// R5.2: explicit authenticated "Disconnect & Close Game"
    StoppedByHostUser,            // host UI "Stop game"
    ClientDisconnected,  // the streaming client went away (game is left running)
    ReplacedByNewLaunch,
    HostStopping,        // host application shutting down / server stopped
};
[[nodiscard]] std::string_view ToString(SessionEndReason r) noexcept;

// R5.4.4: where the game-session worker is during teardown. StopSession logs it while it waits, so a
// field hang names the step that blocks (the R5.4.3 close-and-disconnect hang left no trace after
// "terminated pid=...").
enum class WorkerStage : std::uint8_t {
    Idle,
    Launching,
    WaitingWindow,
    Streaming,
    StoppingCapture,   // pipeline Run returned; joining monitor / audio threads
    ReleasingCapture,  // destroying the WGC session + NVENC encoder (before the game is closed)
    ClosingGame,       // WM_CLOSE, wait, terminate
    RestoringDisplay,
    Exiting,
};
[[nodiscard]] std::string_view ToString(WorkerStage s) noexcept;

struct GameSessionInfo {
    net::GameSessionState state = net::GameSessionState::Disconnected;
    std::string gameTitle;
    std::string launchMode;
    std::uint32_t gamePid = 0;
    std::uintptr_t window = 0;
    std::string lastEnd;  // last END line summary for the host UI
};

// Coordinates a single game-only (or desktop-diagnostic) streaming session:
// launches/attaches authorised games, tracks them by stable process identity,
// runs Windows.Graphics.Capture on the selected game window, captures
// process-tree WASAPI audio + Opus, and delivers focus-gated input.
// All requests are queued to one control thread: network threads never block on
// game shutdown.
class GameSessionCoordinator {
public:
    GameSessionCoordinator(HostConfig config, StreamServer& server, std::shared_ptr<library::GameLibrary> library,
                           std::mutex& libraryMutex, std::shared_ptr<DisplayManager> displayManager = nullptr);
    ~GameSessionCoordinator();
    GameSessionCoordinator(const GameSessionCoordinator&) = delete;
    GameSessionCoordinator& operator=(const GameSessionCoordinator&) = delete;

    void UpdateConfig(const HostConfig& config);
    void OnClientConnected();
    void OnClientDisconnected();

    [[nodiscard]] net::GameCatalogMsg BuildPublicCatalog() const;
    void RequestLaunchGame(const std::string& gameId);
    // R9.0: attached by the Host application only (tests never touch the real speakers).
    void SetHostAudioControl(std::shared_ptr<audio::HostAudioControl> control) { hostAudio_ = std::move(control); }
    [[nodiscard]] audio::HostMuteState HostMute() const { return hostAudio_ ? hostAudio_->State() : audio::HostMuteState::Off; }
    void RequestStopGame();                 // from the client (Return to Library)
    bool RequestCloseGameAndDisconnect();   // R5.2: explicit authenticated "Disconnect & Close Game"
    void RequestStopGameByHostUser();       // from the host UI
    void RequestKeyframe();

    void OnRemoteInput(const net::InputEventMsg& ev);
    void SetAllowRemoteInput(bool allow);
    void EmergencyStopInput();
    // R4.3.2 Host-controlled remote input lock, local input priority & explicit game focus restore.
    void SetHostInputLocked(bool locked);
    void ObserveLocalButton(UINT vk, bool down) { injector_.ObserveLocalButton(vk, down); }
    [[nodiscard]] bool IsHostInputLocked() const { return injector_.IsHostLocked(); }
    void NotifyLocalPhysicalActivity(std::int64_t nowUs);
    // R9.1: every Raw Input mouse packet of the Host window (one thread). True when it paused the remote mouse and keyboard now.
    bool OnLocalMouseSample(const RawMouseSample& sample, std::int64_t nowUs);
    [[nodiscard]] bool LocalMouseHasPriority() const { return injector_.IsPausedByLocalMouse(NowUs()); }
    [[nodiscard]] std::uint32_t LocalMousePauses() const noexcept { return localMousePauses_.load(); }
    bool BringActiveGameToForeground();

    [[nodiscard]] net::GameSessionState SessionState() const noexcept { return gameState_.load(); }
    [[nodiscard]] std::string ActiveGameTitle() const;
    [[nodiscard]] GameSessionInfo Info() const;
    [[nodiscard]] std::optional<PipelineStatsSnapshot> PipelineStats() const;
    [[nodiscard]] bool InputCurrentlyEnabled() const { return injector_.Enabled(); }
    // R4/R4.3: client streaming limits & resolution matching preferences.
    void SetClientPreferences(const net::ClientPreferencesMsg& prefs);
    // R7.0: live bitrate waiting for the session monitor (0 = none); diagnostics and tests.
    [[nodiscard]] std::uint32_t PendingLiveBitrateKbps() const noexcept { return liveBitrateKbps_.load(); }
    // R7.0 codec negotiation.
    void SetHostEncodeMask(std::uint8_t mask) noexcept { hostEncodeMask_ = static_cast<std::uint8_t>(mask | kCodecMaskH264); }
    void SetClientCodecCaps(const net::CodecCapsMsg& caps);
    [[nodiscard]] CodecChoice ResolveLaunchCodec() const;
    [[nodiscard]] VideoCodec SessionCodec() const noexcept { return static_cast<VideoCodec>(sessionCodec_.load()); }
    [[nodiscard]] int PendingLiveAdaptiveBitrate() const noexcept { return liveAbr_.load(); }
    // R4.3: display matching / emergency restoration & last negotiated plan.
    [[nodiscard]] RestoreOutcome RestoreDisplayNow(bool force = true);
    [[nodiscard]] std::optional<NegotiatedStreamPlan> LastNegotiatedPlan() const;
    [[nodiscard]] DisplayMatchDiagnostics DisplayDiagnostics() const;
    [[nodiscard]] net::PipelineBottleneck CurrentBottleneck() const noexcept { return bottleneck_.load(); }
    [[nodiscard]] std::shared_ptr<DisplayManager> GetDisplayManager() const noexcept { return displayManager_; }
    // R4: current remote-input diagnostics (also sent to the client about once a second).
    [[nodiscard]] net::InputDiagnosticsMsg InputDiagnostics() const;

    // Synchronously stops everything (used by the host before tearing the server down).
    void Shutdown();

    // R5.4.4 test seam: replaces the real launch/capture session (RunGameSession) for a validated launch
    // request. The runner gets the worker's stop token and must return once it is requested; the coordinator
    // still performs the real control-loop teardown (StopSession, display restore, DisconnectClient).
    void SetSessionRunnerForTesting(std::function<void(std::stop_token, const std::string& gameId)> runner);
    [[nodiscard]] std::uint64_t CloseAndDisconnectCompletions() const noexcept { return closeAndDisconnectCompleted_.load(); }
    [[nodiscard]] WorkerStage CurrentWorkerStage() const noexcept { return workerStage_.load(); }

    // R6.0 virtual Xbox 360 controllers (ViGEmBus when installed, otherwise "unavailable"). Packets go through the same
    // gates as keyboard/mouse; every gate change, disconnect and session end neutralises / unplugs the pads.
    void OnRemoteGamepad(const net::GamepadStateV2Msg& state);
    void OnGamepadMalformed();
    void OnClientGamepadSupport(bool supported);
    [[nodiscard]] input::GamepadCounters GamepadStats() const;
    [[nodiscard]] bool GamepadBackendAvailable() const;
    [[nodiscard]] std::string GamepadBackendStatus() const;
    [[nodiscard]] input::GamepadGate CurrentGamepadGate() const;
    // Test seams: a mock backend (before any session) and a fake game window for the focus/lock gates.
    void SetGamepadBackendForTesting(std::unique_ptr<input::IVirtualGamepadBackend> backend);
    void SetInputTargetForTesting(HWND window, input::InputInjector::TargetValidator foregroundValidator);

private:
    enum class CommandKind : std::uint8_t { ClientConnected, ClientDisconnected, Launch, StopByClient, CloseAndDisconnectByClient, StopByHost, InputChanged, Shutdown };
    struct Command {
        CommandKind kind;
        std::string gameId;
    };

    void Enqueue(Command c);
    void ControlLoop(std::stop_token stop);
    void StopSession(SessionEndReason reason);
    void StartGameSession(const std::string& gameId);
    void RunDesktopDiagnostic(std::stop_token stop);
    void RunGameSession(std::stop_token stop, library::GameEntry game);
    void RunGameAudio(std::stop_token stop);
    void SendStatus(net::GameSessionState st, const std::string& gameId, const std::string& detail,
                    net::SessionError error = net::SessionError::None);
    void ReturnToLibrary(const std::string& gameId, const std::string& detail, net::SessionError error);

    mutable std::mutex mutex_;
    HostConfig config_;
    StreamServer& server_;
    std::shared_ptr<library::GameLibrary> library_;
    std::mutex& libraryMutex_;
    std::shared_ptr<DisplayManager> displayManager_;
    std::optional<NegotiatedStreamPlan> lastPlan_;  // guarded by mutex_

    input::InputInjector injector_;
    std::mutex inputPublicationMutex_;
    std::atomic<bool> connectionReadyForInput_{false};
    std::atomic<net::GameSessionState> gameState_{net::GameSessionState::Disconnected};
    std::string activeGameId_;
    std::string activeGameTitle_;
    std::string activeLaunchMode_;
    std::string lastEnd_;
    std::set<std::string> ownedGames_;  // games this host instance launched (closable after resume)
    // A game OrbitStream launched whose client disconnected: kept running for resume, closed when the
    // host stops or another game is launched.
    std::shared_ptr<GameSessionProcess> lingering_;
    std::string lingeringGameId_;
    void CloseLingering(SessionEndReason reason);

    mutable std::mutex pipeMutex_;
    std::shared_ptr<CaptureEncodePipeline> activePipeline_;
    std::shared_ptr<GameSessionProcess> activeProcess_;
    std::atomic<std::uintptr_t> currentWindow_{0};
    std::atomic<std::uint32_t> audioPid_{0};
    std::shared_ptr<audio::HostAudioControl> hostAudio_;
    void ApplyInputPolicy(const HostConfig& config);
    LocalMouseDetector localMouse_;
    std::atomic<std::uint32_t> localMousePauses_{0};  // since the Host started streaming
    std::optional<net::ClientPreferencesMsg> clientPrefs_;  // guarded by mutex_
    std::optional<net::CodecCapsMsg> clientCodecCaps_;      // R7.0, guarded by mutex_
    std::atomic<std::uint8_t> hostEncodeMask_{kCodecMaskH264};
    std::atomic<std::uint8_t> sessionCodec_{static_cast<std::uint8_t>(VideoCodec::H264)};
    std::atomic<std::uint32_t> liveBitrateKbps_{0};  // R7.0 live ClientPreferences changes (session monitor)
    std::atomic<int> liveAbr_{-1};
    std::atomic<std::uint32_t> gamePid_{0};
    std::atomic<bool> targetElevated_{false};
    std::atomic<net::PipelineBottleneck> bottleneck_{net::PipelineBottleneck::None};
    std::string activeExeName_;  // guarded by mutex_
    void PublishInputDiagnostics();
    std::atomic<SessionEndReason> stopReason_{SessionEndReason::HostStopping};

    std::atomic<std::uint32_t> audioSeq_{0};
    // R5.4.4: the worker publishes its stage and signals its end AFTER every local (pipeline, process, threads)
    // was destroyed, so StopSession can wait with progress logs instead of an opaque, unbounded join().
    std::atomic<WorkerStage> workerStage_{WorkerStage::Idle};
    std::mutex workerDoneMutex_;
    std::condition_variable workerDoneCv_;
    bool workerDone_ = true;  // guarded by workerDoneMutex_
    std::atomic<std::uint64_t> closeAndDisconnectCompleted_{0};
    std::function<void(std::stop_token, const std::string&)> testRunner_;  // guarded by mutex_
    // R6.0: declared before worker_ / control_ so both threads are joined before the pads are destroyed.
    mutable std::mutex gamepadMutex_;
    std::shared_ptr<input::VirtualGamepadManager> gamepads_;  // guarded by gamepadMutex_ (pointer only)
    [[nodiscard]] std::shared_ptr<input::VirtualGamepadManager> Gamepads() const;
    void PublishGamepadStatus();
    void StartWorker(std::function<void(std::stop_token)> body);
    void JoinWorker(SessionEndReason reason);
    std::jthread worker_;

    std::mutex cmdMutex_;
    std::condition_variable_any cmdCv_;
    std::deque<Command> commands_;
    bool shutdownDone_ = false;
    std::jthread control_;  // declared last: started after all members exist
};

}  // namespace orbit::host
