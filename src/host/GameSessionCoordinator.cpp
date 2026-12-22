#include "host/GameSessionCoordinator.h"

#include <chrono>
#include <format>
#include <utility>
#include <vector>

#include "core/Clock.h"
#include "core/Log.h"
#include "host/LiveStreamControl.h"
#include "orbit/Version.h"
#include "platform/Win32.h"

namespace orbit::host {

using namespace std::chrono_literals;

namespace {

// Stable-window requirement before capture starts (rejects splash / bootstrap windows that
// live for less than this) and grace periods for launcher -> game process hand-offs.
constexpr std::int64_t kWindowStableUs = 1'500'000;
constexpr std::int64_t kHandoffBeforeWindowUs = 20'000'000;
constexpr std::int64_t kHandoffWhilePlayingUs = 10'000'000;
constexpr std::uint32_t kGracefulCloseMs = 10'000;
constexpr std::uint32_t kGracefulCloseOnHostExitMs = 5'000;

net::SessionError ErrorFor(SessionEndReason r) {
    switch (r) {
        case SessionEndReason::GameExited: return net::SessionError::GameExited;
        case SessionEndReason::GameCrashed: return net::SessionError::GameCrashed;
        case SessionEndReason::GameExitedBeforeWindow: return net::SessionError::GameExited;
        case SessionEndReason::WindowTimeout: return net::SessionError::WindowTimeout;
        case SessionEndReason::LaunchFailed: return net::SessionError::LaunchFailed;
        case SessionEndReason::CaptureFailed: return net::SessionError::CaptureFailed;
        case SessionEndReason::StoppedByClient:
        case SessionEndReason::ClosedAndDisconnectedByClient:
        case SessionEndReason::StoppedByHostUser: return net::SessionError::StoppedByUser;
        default: return net::SessionError::None;
    }
}

bool ShouldCloseGame(SessionEndReason r) {
    switch (r) {
        case SessionEndReason::StoppedByClient:
        case SessionEndReason::ClosedAndDisconnectedByClient:
        case SessionEndReason::StoppedByHostUser:
        case SessionEndReason::ReplacedByNewLaunch:
        case SessionEndReason::WindowTimeout:
        case SessionEndReason::CaptureFailed:
        case SessionEndReason::HostStopping: return true;
        default: return false;  // game already gone, or client dropped: leave it running for resume
    }
}

std::string DescribeExit(const std::optional<GameExitInfo>& e) {
    if (!e) return "exit code unknown";
    return std::format("last process pid={} {} exit=0x{:08X}{}", e->pid,
                       platform::WideToUtf8(ImageFileName(NormalizeImagePath(e->image))), e->exitCode,
                       IsCrashExitCode(e->exitCode) ? " (crash)" : "");
}

DisplayPolicy BuildDisplayPolicy(const HostConfig& cfg) {
    DisplayPolicy p;
    p.allowRemoteDisplaySwitch = cfg.allowRemoteDisplaySwitch;
    p.mode = static_cast<DisplayMatchMode>(std::clamp<int>(cfg.displayMatchMode, 0, 2));
    p.targetDisplayIndex = cfg.displayIndex;
    p.maxWidth = cfg.maxClientWidth;
    p.maxHeight = cfg.maxClientHeight;
    p.maxFps = cfg.maxClientFps;
    p.maxBitrateKbps = cfg.maxClientBitrateKbps;
    p.autoRestore = cfg.autoRestoreDisplay;
    p.reconnectGraceSeconds = cfg.displayReconnectGraceSeconds;
    return p;
}

ClientStreamRequest BuildStreamRequest(const std::optional<net::ClientPreferencesMsg>& prefs, const VideoConfig& hostDefaults) {
    ClientStreamRequest r;
    if (!prefs) return r;
    r.requestedWidth = prefs->requestedWidth ? prefs->requestedWidth : prefs->maxWidth;
    r.requestedHeight = prefs->requestedHeight ? prefs->requestedHeight : prefs->maxHeight;
    r.requestedFps = prefs->requestedFps ? prefs->requestedFps : prefs->maxFps;
    r.requestedBitrateKbps = prefs->requestedBitrateKbps ? prefs->requestedBitrateKbps : prefs->maxBitrateKbps;
    if (prefs->preferredCodec >= 1 && prefs->preferredCodec <= 3) {
        r.codec = static_cast<VideoCodec>(prefs->preferredCodec);
    } else {
        r.codec = hostDefaults.codec;
    }
    r.wantHostDisplayMatch = (prefs->flags & net::kPrefFlagMatchHostDisplay) != 0;
    r.adaptiveBitrate = (prefs->flags & net::kPrefFlagAdaptiveBitrate) != 0;
    return r;
}

std::filesystem::path DefaultDisplayRecoveryPath() {
    if (auto dir = platform::AppDataDirectory()) return *dir / L"display_recovery.conf";
    return {};
}

}  // namespace

std::string_view ToString(WorkerStage s) noexcept {
    switch (s) {
        case WorkerStage::Idle: return "idle";
        case WorkerStage::Launching: return "launching";
        case WorkerStage::WaitingWindow: return "waiting-window";
        case WorkerStage::Streaming: return "streaming";
        case WorkerStage::StoppingCapture: return "stopping-capture";
        case WorkerStage::ReleasingCapture: return "releasing-capture";
        case WorkerStage::ClosingGame: return "closing-game";
        case WorkerStage::RestoringDisplay: return "restoring-display";
        case WorkerStage::Exiting: return "exiting";
    }
    return "?";
}

std::string_view ToString(SessionEndReason r) noexcept {
    switch (r) {
        case SessionEndReason::GameExited: return "game-exited";
        case SessionEndReason::GameCrashed: return "game-crashed";
        case SessionEndReason::GameExitedBeforeWindow: return "game-exited-before-window";
        case SessionEndReason::WindowTimeout: return "window-timeout";
        case SessionEndReason::LaunchFailed: return "launch-failed";
        case SessionEndReason::CaptureFailed: return "capture-failed";
        case SessionEndReason::StoppedByClient: return "stopped-by-client";
        case SessionEndReason::ClosedAndDisconnectedByClient: return "closed-and-disconnected-by-client";
        case SessionEndReason::StoppedByHostUser: return "stopped-by-host-user";
        case SessionEndReason::ClientDisconnected: return "client-disconnected";
        case SessionEndReason::ReplacedByNewLaunch: return "replaced-by-new-launch";
        case SessionEndReason::HostStopping: return "host-stopping";
    }
    return "?";
}

GameSessionCoordinator::GameSessionCoordinator(HostConfig config, StreamServer& server,
                                               std::shared_ptr<library::GameLibrary> library,
                                               std::mutex& libraryMutex,
                                               std::shared_ptr<DisplayManager> displayManager)
    : config_(std::move(config)),
      server_(server),
      library_(std::move(library)),
      libraryMutex_(libraryMutex),
      displayManager_(displayManager ? std::move(displayManager)
                                     : std::make_shared<DisplayManager>(CreateWin32DisplayBackend(), DefaultDisplayRecoveryPath())) {
    ApplyInputPolicy(config_);
    gamepads_ = std::make_shared<input::VirtualGamepadManager>(input::CreateViGEmGamepadBackend());
    gamepads_->SetRumbleHandler([this](const net::GamepadRumbleMsg& r) { server_.SendGamepadRumble(r); });
    control_ = std::jthread([this](std::stop_token st) { ControlLoop(st); });
}

GameSessionCoordinator::~GameSessionCoordinator() {
    Shutdown();
    control_.request_stop();
    cmdCv_.notify_all();
    if (control_.joinable()) control_.join();
}

void GameSessionCoordinator::Shutdown() {
    std::unique_lock lock(cmdMutex_);
    if (shutdownDone_ || !control_.joinable()) return;
    commands_.push_back({CommandKind::Shutdown, {}});
    cmdCv_.notify_all();
    cmdCv_.wait(lock, [this] { return shutdownDone_; });
}

void GameSessionCoordinator::Enqueue(Command c) {
    {
        std::lock_guard lock(cmdMutex_);
        if (shutdownDone_) return;
        // A newer launch/stop supersedes queued ones (double clicks, impatient users).
        if (c.kind == CommandKind::Launch || c.kind == CommandKind::StopByClient) {
            std::erase_if(commands_, [](const Command& q) {
                return q.kind == CommandKind::Launch || q.kind == CommandKind::StopByClient;
            });
        }
        if (c.kind == CommandKind::InputChanged && !commands_.empty() && commands_.back().kind == c.kind) return;
        commands_.push_back(std::move(c));
    }
    cmdCv_.notify_all();
}

void GameSessionCoordinator::ControlLoop(std::stop_token stop) {
    platform::SetCurrentThreadName(L"orbit-session-control");
    platform::ComScope com;
    bool mousePaused = false;  // R9.1: the client is told as soon as the pause ends, not at the next periodic report
    while (true) {
        Command cmd;
        if (mousePaused && !injector_.IsPausedByLocalMouse(NowUs())) {
            mousePaused = false;
            PublishInputDiagnostics();
        }
        {
            std::unique_lock lock(cmdMutex_);
            const bool pendingGrace = displayManager_ && displayManager_->StatusSnapshot().pendingGraceRestore;
            if (pendingGrace || mousePaused) {
                auto wait = std::chrono::microseconds(500ms);
                if (mousePaused) wait = std::clamp(std::chrono::microseconds(injector_.LocalMousePauseEndUs() - NowUs()), std::chrono::microseconds(1ms), wait);
                cmdCv_.wait_for(lock, stop, wait, [this] { return !commands_.empty(); });
            } else {
                cmdCv_.wait(lock, stop, [this] { return !commands_.empty(); });
            }
            if (commands_.empty()) {
                if (displayManager_) (void)displayManager_->Tick(NowUs());
                if (stop.stop_requested()) break;
                continue;
            }
            cmd = std::move(commands_.front());
            commands_.pop_front();
        }
        switch (cmd.kind) {
            case CommandKind::ClientConnected: {
                if (displayManager_) displayManager_->CancelReconnectGrace();
                StopSession(SessionEndReason::ClientDisconnected);
                HostConfig cfg;
                {
                    std::lock_guard lock(mutex_);
                    cfg = config_;
                    activeGameId_.clear();
                    activeGameTitle_.clear();
                }
                if (auto gp = Gamepads()) gp->ResetCounters();  // R6.0: per-session gamepad counters
                connectionReadyForInput_ = true;
                if (cfg.desktopDiagnostic) {
                    gameState_ = net::GameSessionState::Playing;
                    StartWorker([this](std::stop_token st) { RunDesktopDiagnostic(st); });
                } else {
                    gameState_ = net::GameSessionState::GameSelection;
                    server_.SendInputStatus({false, "Select a game first"});
                    PublishInputDiagnostics();
                }
                break;
            }
            case CommandKind::ClientDisconnected: {
                StopSession(SessionEndReason::ClientDisconnected);
                gameState_ = net::GameSessionState::Disconnected;
                HostConfig cfg;
                {
                    std::lock_guard lock(mutex_);
                    cfg = config_;
                }
                if (displayManager_ && cfg.autoRestoreDisplay && displayManager_->StatusSnapshot().switched) {
                    if (cfg.displayReconnectGraceSeconds == 0) {
                        (void)displayManager_->Restore(false);
                    } else {
                        displayManager_->BeginReconnectGrace(NowUs(), cfg.displayReconnectGraceSeconds);
                        ORBIT_LOG_INFO("display", "client disconnected: display restore scheduled after {} s grace period",
                                       cfg.displayReconnectGraceSeconds);
                    }
                }
                break;
            }
            case CommandKind::Launch:
                StartGameSession(cmd.gameId);
                break;
            case CommandKind::StopByClient:
            case CommandKind::StopByHost: {
                const auto st = gameState_.load();
                if (st == net::GameSessionState::Disconnected || st == net::GameSessionState::GameSelection) break;
                ORBIT_LOG_INFO("session", "stop game requested by {}", cmd.kind == CommandKind::StopByClient ? "client" : "host user");
                std::string id;
                {
                    std::lock_guard lock(mutex_);
                    id = activeGameId_;
                }
                StopSession(cmd.kind == CommandKind::StopByClient ? SessionEndReason::StoppedByClient
                                                                  : SessionEndReason::StoppedByHostUser);
                ReturnToLibrary(id, "Game closed", net::SessionError::StoppedByUser);
                break;
            }
            case CommandKind::CloseAndDisconnectByClient: {
                if (IsHostInputLocked()) {
                    ORBIT_LOG_WARN("session", "close-and-disconnect rejected on control loop: Host input lock became active");
                    break;
                }
                std::string id, title, exe;
                {
                    std::lock_guard lock(mutex_);
                    id = activeGameId_;
                    title = activeGameTitle_;
                    exe = activeExeName_;
                }
                const std::uint32_t pid = gamePid_.load();
                ORBIT_LOG_INFO("session",
                               "close-and-disconnect authorized (version={} game='{}' id='{}' exe='{}' pid={}): "
                               "attempting graceful WM_CLOSE then disconnecting client",
                               kVersionString, title, id, exe, pid);
                const std::int64_t t0 = NowUs();
                StopSession(SessionEndReason::ClosedAndDisconnectedByClient);
                if (displayManager_) (void)displayManager_->Restore(false);
                gameState_ = net::GameSessionState::Disconnected;
                server_.DisconnectClient();
                ++closeAndDisconnectCompleted_;
                ORBIT_LOG_INFO("session", "close-and-disconnect completed (game='{}' pid={}) in {:.1f}s", title, pid,
                               (NowUs() - t0) / 1e6);
                break;
            }
            case CommandKind::InputChanged:
                mousePaused = injector_.IsPausedByLocalMouse(NowUs());
                PublishInputDiagnostics();
                break;
            case CommandKind::Shutdown: {
                StopSession(SessionEndReason::HostStopping);
                if (displayManager_) (void)displayManager_->Restore(false);
                std::lock_guard lock(cmdMutex_);
                shutdownDone_ = true;
                commands_.clear();
                cmdCv_.notify_all();
                return;
            }
        }
    }
}

void GameSessionCoordinator::UpdateConfig(const HostConfig& config) {
    {
        std::lock_guard lock(mutex_);
        config_ = config;
    }
    ApplyInputPolicy(config);
}

void GameSessionCoordinator::ApplyInputPolicy(const HostConfig& config) {
    injector_.SetLocalPriorityMode(
        static_cast<input::LocalInputPriorityMode>(std::clamp<int>(config.localInputPriorityMode, 0, 2)));
    injector_.SetLocalMousePriority(config.localMousePriority, static_cast<std::int64_t>(config.localMouseCooldownMs) * 1000);
    Enqueue({CommandKind::InputChanged, {}});  // switched off during a pause: the client learns it now
}

bool GameSessionCoordinator::OnLocalMouseSample(const RawMouseSample& sample, std::int64_t nowUs) {
    if (!localMouse_.OnSample(sample, nowUs) || !injector_.NotifyLocalMouse(nowUs)) return false;
    ++localMousePauses_;
    Enqueue({CommandKind::InputChanged, {}});  // the virtual gamepads are left alone
    return true;
}

net::GameCatalogMsg GameSessionCoordinator::BuildPublicCatalog() const {
    std::lock_guard lock(libraryMutex_);
    net::GameCatalogMsg msg;
    if (!library_) return msg;
    for (const auto& g : library_->ListAuthorizedPublic()) {
        msg.games.push_back({g.id, g.title, g.artworkPng});
    }
    return msg;
}

void GameSessionCoordinator::SendStatus(net::GameSessionState st, const std::string& gameId, const std::string& detail,
                                        net::SessionError error) {
    gameState_ = st;
    server_.SendSessionStatus({st, gameId, detail, error});
}

void GameSessionCoordinator::ReturnToLibrary(const std::string& gameId, const std::string& detail, net::SessionError error) {
    server_.SendInputStatus({false, "Game session ended"});
    SendStatus(net::GameSessionState::GameClosed, gameId, detail, error);
    SendStatus(net::GameSessionState::ReturningToLibrary, gameId, "Returning to library", error);
    server_.SendGameCatalog(BuildPublicCatalog());
    SendStatus(net::GameSessionState::GameSelection, gameId, detail, error);
    std::lock_guard lock(mutex_);
    activeGameId_.clear();
    activeGameTitle_.clear();
    activeLaunchMode_.clear();
}

void GameSessionCoordinator::SetSessionRunnerForTesting(std::function<void(std::stop_token, const std::string&)> runner) {
    std::lock_guard lock(mutex_);
    testRunner_ = std::move(runner);
}

void GameSessionCoordinator::StartWorker(std::function<void(std::stop_token)> body) {
    // Only the control loop starts / joins the worker, so no other worker can be running here.
    {
        std::lock_guard lock(workerDoneMutex_);
        workerDone_ = false;
    }
    workerStage_ = WorkerStage::Launching;
    worker_ = std::jthread([this, body = std::move(body)](std::stop_token st) {
        body(st);  // every local of the session (pipeline, game process, helper threads) is destroyed inside
        // R6.0: game exit / close-and-disconnect / replacement: no virtual controller outlives its session.
        if (auto gp = Gamepads()) gp->UnplugAll();
        workerStage_ = WorkerStage::Idle;
        {
            std::lock_guard lock(workerDoneMutex_);
            workerDone_ = true;
        }
        workerDoneCv_.notify_all();
    });
}

void GameSessionCoordinator::JoinWorker(SessionEndReason reason) {
    if (!worker_.joinable()) return;
    stopReason_ = reason;
    worker_.request_stop();
    // R5.4.4: wait with progress instead of an opaque join(), so a teardown step that blocks is named in
    // host.log. The join below is immediate once the body returned.
    const std::int64_t t0 = NowUs();
    {
        std::unique_lock lock(workerDoneMutex_);
        while (!workerDoneCv_.wait_for(lock, 5s, [this] { return workerDone_; })) {
            ORBIT_LOG_WARN("session", "stop ({}): still waiting for the session worker after {:.1f}s (stage={})", ToString(reason),
                           (NowUs() - t0) / 1e6, ToString(workerStage_.load()));
        }
    }
    worker_.join();
    const std::int64_t tookUs = NowUs() - t0;
    if (tookUs > 2'000'000) {
        ORBIT_LOG_INFO("session", "stop ({}): session worker finished after {:.1f}s", ToString(reason), tookUs / 1e6);
    }
}

void GameSessionCoordinator::StopSession(SessionEndReason reason) {
    injector_.ClearActiveTarget();
    injector_.DisableAndRelease();
    if (auto gp = Gamepads()) gp->UnplugAll();  // R6.0: before the session state is torn down
    JoinWorker(reason);
    {
        std::lock_guard lock(pipeMutex_);
        activePipeline_.reset();
        activeProcess_.reset();
    }
    currentWindow_ = 0;
    audioPid_ = 0;
    if (reason == SessionEndReason::HostStopping) CloseLingering(reason);
}

void GameSessionCoordinator::CloseLingering(SessionEndReason reason) {
    std::shared_ptr<GameSessionProcess> p;
    std::string id;
    {
        std::lock_guard lock(pipeMutex_);
        p = std::move(lingering_);
        id = std::move(lingeringGameId_);
        lingering_.reset();
        lingeringGameId_.clear();
    }
    if (!p) return;
    p->Refresh();
    if (!p->IsAlive()) return;
    ORBIT_LOG_INFO("session", "closing '{}' left running after the client disconnected ({})", id, ToString(reason));
    p->CloseGame(reason == SessionEndReason::HostStopping ? kGracefulCloseOnHostExitMs : kGracefulCloseMs);
}

void GameSessionCoordinator::OnClientConnected() {
    connectionReadyForInput_ = false;
    Enqueue({CommandKind::ClientConnected, {}});
}
void GameSessionCoordinator::OnClientDisconnected() {
    connectionReadyForInput_ = false;
    injector_.DisableAndRelease();
    if (auto gp = Gamepads()) gp->UnplugAll();
    {
        std::lock_guard lock(mutex_);
        clientPrefs_.reset();  // the next client sends its own limits
        clientCodecCaps_.reset();  // R7.0: legacy clients never send CodecCaps -> H.264
        liveBitrateKbps_ = 0;  // R7.0
        liveAbr_ = -1;
    }
    Enqueue({CommandKind::ClientDisconnected, {}});
}
void GameSessionCoordinator::RequestLaunchGame(const std::string& gameId) { Enqueue({CommandKind::Launch, gameId}); }
void GameSessionCoordinator::RequestStopGame() { Enqueue({CommandKind::StopByClient, {}}); }
bool GameSessionCoordinator::RequestCloseGameAndDisconnect() {
    bool allowRemote = false;
    std::string id, title, exe;
    {
        std::lock_guard lock(mutex_);
        allowRemote = config_.allowRemoteInput;
        id = activeGameId_;
        title = activeGameTitle_;
        exe = activeExeName_;
    }
    const std::uint32_t pid = gamePid_.load();
    if (IsHostInputLocked() || !allowRemote) {
        ORBIT_LOG_WARN("session",
                       "rejected CloseGameAndDisconnectRequest (version={} game='{}' exe='{}' pid={} locked={} allowRemote={})",
                       kVersionString, title, exe, pid, IsHostInputLocked() ? "yes" : "no", allowRemote ? "yes" : "no");
        SendStatus(gameState_.load(), id,
                   "Remote control is locked or disabled by the Host; the game was not closed.",
                   net::SessionError::CloseRejectedByHostPolicy);
        return false;
    }
    Enqueue({CommandKind::CloseAndDisconnectByClient, id});
    return true;
}
void GameSessionCoordinator::RequestStopGameByHostUser() { Enqueue({CommandKind::StopByHost, {}}); }

void GameSessionCoordinator::StartGameSession(const std::string& gameId) {
    HostConfig cfg;
    {
        std::lock_guard lock(mutex_);
        cfg = config_;
    }
    if (cfg.desktopDiagnostic) return;
    std::function<void(std::stop_token, const std::string&)> runner;
    {
        std::lock_guard lock(mutex_);
        runner = testRunner_;
    }
    if (runner) {  // R5.4.4 test seam (never set by the host application)
        StopSession(SessionEndReason::ReplacedByNewLaunch);
        {
            std::lock_guard lock(mutex_);
            activeGameId_ = gameId;
            activeGameTitle_ = gameId;
        }
        gameState_ = net::GameSessionState::Playing;
        StartWorker([runner = std::move(runner), gameId](std::stop_token st) { runner(st, gameId); });
        return;
    }

    library::GameEntry entry;
    {
        std::lock_guard lock(libraryMutex_);
        if (!library_) {
            SendStatus(net::GameSessionState::GameSelection, gameId, "Library unavailable", net::SessionError::HostError);
            return;
        }
        auto valid = library_->ValidateLaunchRequest(gameId);
        if (!valid) {
            ORBIT_LOG_WARN("session", "rejected launch of '{}': {}", gameId, valid.error().Describe());
            SendStatus(net::GameSessionState::GameSelection, gameId, valid.error().message,
                       valid.error().code == ErrorCode::PermissionDenied ? net::SessionError::NotAuthorized
                                                                         : net::SessionError::LaunchFailed);
            return;
        }
        entry = std::move(*valid);
    }

    StopSession(SessionEndReason::ReplacedByNewLaunch);
    {
        // Same game: the new session attaches to the running instance (resume). Other game: close it.
        bool sameGame = false;
        {
            std::lock_guard lock(pipeMutex_);
            sameGame = lingering_ && lingeringGameId_ == entry.id;
            if (sameGame) {
                lingering_.reset();
                lingeringGameId_.clear();
            }
        }
        if (!sameGame) CloseLingering(SessionEndReason::ReplacedByNewLaunch);
    }
    {
        std::lock_guard lock(mutex_);
        activeGameId_ = entry.id;
        activeGameTitle_ = entry.title;
    }
    StartWorker([this, entry = std::move(entry)](std::stop_token st) mutable { RunGameSession(st, std::move(entry)); });
}

void GameSessionCoordinator::RequestKeyframe() {
    std::lock_guard lock(pipeMutex_);
    if (activePipeline_) activePipeline_->RequestKeyframe();
}

void GameSessionCoordinator::OnRemoteInput(const net::InputEventMsg& ev) {
    if (!connectionReadyForInput_ || gameState_.load() != net::GameSessionState::Playing) return;
    (void)injector_.Deliver(ev, NowUs());
}

void GameSessionCoordinator::SetAllowRemoteInput(bool allow) {
    {
        std::lock_guard lock(mutex_);
        config_.allowRemoteInput = allow;
    }
    if (allow && gameState_.load() == net::GameSessionState::Playing) {
        injector_.EnableByLocalUser();
        const bool locked = injector_.IsHostLocked();
        server_.SendInputStatus({!locked, locked ? "Remote input locked by Host" : "Remote input enabled for active game"});
    } else {
        injector_.DisableAndRelease();
        if (auto gp = Gamepads()) gp->NeutralizeAll();
        server_.SendInputStatus({false, allow ? "Waiting for active game" : "Remote input disabled by host"});
    }
    PublishInputDiagnostics();
}

void GameSessionCoordinator::SetHostInputLocked(bool locked) {
    injector_.SetHostLocked(locked);
    if (locked) {
        if (auto gp = Gamepads()) gp->NeutralizeAll();
    }
    Enqueue({CommandKind::InputChanged, {}});
}

void GameSessionCoordinator::NotifyLocalPhysicalActivity(std::int64_t nowUs) {
    if (injector_.NotifyLocalPhysicalActivity(nowUs)) {
        if (injector_.GamepadGateNow(nowUs) != input::GamepadGate::Allowed) {
            if (auto gp = Gamepads()) gp->NeutralizeAll();
        }
        Enqueue({CommandKind::InputChanged, {}});
    }
}

bool GameSessionCoordinator::BringActiveGameToForeground() {
    const bool ok = injector_.BringTargetToForeground();
    PublishInputDiagnostics();
    return ok;
}

void GameSessionCoordinator::EmergencyStopInput() {
    {
        std::lock_guard lock(mutex_);
        config_.allowRemoteInput = false;
    }
    injector_.EmergencyStop();
    if (auto gp = Gamepads()) gp->NeutralizeAll();
    server_.SendInputStatus({false, "Emergency stop activated by host"});
    PublishInputDiagnostics();
}

std::string GameSessionCoordinator::ActiveGameTitle() const {
    std::lock_guard lock(mutex_);
    return activeGameTitle_;
}

GameSessionInfo GameSessionCoordinator::Info() const {
    GameSessionInfo i;
    i.state = gameState_.load();
    {
        std::lock_guard lock(mutex_);
        i.gameTitle = activeGameTitle_;
        i.launchMode = activeLaunchMode_;
        i.lastEnd = lastEnd_;
    }
    i.gamePid = audioPid_.load();
    i.window = currentWindow_.load();
    return i;
}

std::optional<PipelineStatsSnapshot> GameSessionCoordinator::PipelineStats() const {
    // R5.4.4: read under pipeMutex_ instead of copying the shared_ptr out. A copy held by the UI thread could
    // become the last reference when the worker released the pipeline, running the WGC/NVENC teardown on the
    // UI thread. Stats() only reads counters, so holding the lock is cheap.
    std::lock_guard lock(pipeMutex_);
    if (!activePipeline_) return std::nullopt;
    return activePipeline_->Stats();
}

void GameSessionCoordinator::RunDesktopDiagnostic(std::stop_token stop) {
    platform::SetCurrentThreadName(L"orbit-desktop-diag");
    platform::ComScope com;
    HostConfig cfg;
    {
        std::lock_guard lock(mutex_);
        cfg = config_;
    }
    CaptureEncodeOptions opts;
    opts.sourceKind = CaptureSourceKind::DesktopDiagnostic;
    opts.displayIndex = cfg.displayIndex;
    opts.video = cfg.video;
    opts.video.codec = VideoCodec::H264;  // R7.0: the desktop diagnostic stream is always H.264 (StreamConfig codec 1)

    auto pipeline = CaptureEncodePipeline::Create(opts);
    if (!pipeline) {
        ORBIT_LOG_ERROR("session", "desktop diagnostic failed: {}", pipeline.error().Describe());
        server_.DisconnectClient();
        return;
    }
    std::shared_ptr<CaptureEncodePipeline> p(std::move(*pipeline));
    {
        std::lock_guard lock(pipeMutex_);
        activePipeline_ = p;
    }
    auto st = p->Run(stop, [this](encoder::EncodedFrame&& f) { server_.OfferFrame(std::move(f)); });
    if (!st && !stop.stop_requested()) {
        ORBIT_LOG_ERROR("session", "desktop diagnostic stopped: {}", st.error().Describe());
        server_.DisconnectClient();
    }
    std::lock_guard lock(pipeMutex_);
    activePipeline_.reset();
}

void GameSessionCoordinator::RunGameSession(std::stop_token stop, library::GameEntry game) {
    platform::SetCurrentThreadName(L"orbit-game-session");
    platform::ComScope com;
    const std::int64_t t0 = NowUs();

    auto status = [&](net::GameSessionState st, const std::string& detail, net::SessionError err = net::SessionError::None) {
        SendStatus(st, game.id, detail, err);
    };
    std::shared_ptr<GameSessionProcess> proc;
    // One place that ends the session: logs the reason, closes the game when appropriate and
    // returns the client to the library (unless the client is gone or the host is stopping).
    auto finish = [&](SessionEndReason reason, const std::string& detail,
                      std::optional<net::SessionError> errorOverride = std::nullopt) {
        {
            const auto c = injector_.Counters();
            ORBIT_LOG_INFO("input", "session input summary: received {} accepted {} injected {} refused-by-windows {} (last error {}) "
                                    "rejected: disabled {} focus {} shortcut {} rate {} invalid {}",
                           c.received, c.accepted, c.injected, c.injectFailures, c.lastInjectError, c.rejectedDisabled,
                           c.rejectedFocus, c.rejectedShortcut, c.rejectedRate, c.rejectedInvalid);
        }
        const auto exitInfo = proc ? proc->LastExit() : std::nullopt;
        const std::string line = std::format("END game='{}' reason={} after={:.1f}s mode={} {}{}", game.title, ToString(reason),
                                             (NowUs() - t0) / 1e6, proc ? ToString(proc->Mode()) : "none", detail,
                                             exitInfo ? " | " + DescribeExit(exitInfo) : "");
        if (reason == SessionEndReason::GameCrashed || reason == SessionEndReason::LaunchFailed ||
            reason == SessionEndReason::CaptureFailed || reason == SessionEndReason::WindowTimeout ||
            reason == SessionEndReason::GameExitedBeforeWindow) {
            ORBIT_LOG_WARN("session", "{}", line);
        } else {
            ORBIT_LOG_INFO("session", "{}", line);
        }
        {
            std::lock_guard lock(mutex_);
            lastEnd_ = line;
        }
        injector_.ClearActiveTarget();
        injector_.DisableAndRelease();
        if (proc && ShouldCloseGame(reason)) {
            workerStage_ = WorkerStage::ClosingGame;
            proc->CloseGame(reason == SessionEndReason::HostStopping ? kGracefulCloseOnHostExitMs : kGracefulCloseMs);
        } else if (proc && reason == SessionEndReason::ClientDisconnected && proc->IsAlive()) {
            ORBIT_LOG_INFO("session", "client disconnected: leaving '{}' running (Play again resumes it; "
                           "closed when the host stops)", game.title);
            if (proc->LaunchedByOrbit()) {
                std::lock_guard lock(pipeMutex_);
                lingering_ = proc;
                lingeringGameId_ = game.id;
            }
        }
        {
            std::lock_guard lock(pipeMutex_);
            activePipeline_.reset();
            activeProcess_.reset();
        }
        currentWindow_ = 0;
        audioPid_ = 0;
        workerStage_ = WorkerStage::RestoringDisplay;
        // R4.3: restore Host display on game closure, failure, stop or host shutdown.
        // On ClientDisconnected, preserve the bounded reconnection grace period instead of thrashing.
        if (displayManager_ && displayManager_->StatusSnapshot().switched) {
            HostConfig restoreCfg;
            {
                std::lock_guard lock(mutex_);
                restoreCfg = config_;
            }
            if (reason == SessionEndReason::ClientDisconnected) {
                if (restoreCfg.autoRestoreDisplay) {
                    if (restoreCfg.displayReconnectGraceSeconds == 0) (void)displayManager_->Restore(false);
                    else displayManager_->BeginReconnectGrace(NowUs(), restoreCfg.displayReconnectGraceSeconds);
                }
            } else if (restoreCfg.autoRestoreDisplay || reason == SessionEndReason::HostStopping) {
                (void)displayManager_->Restore(false);
            }
        }
        const bool clientAlive = reason != SessionEndReason::ClientDisconnected &&
                                 reason != SessionEndReason::ClosedAndDisconnectedByClient &&
                                 reason != SessionEndReason::HostStopping;
        const bool replaced = reason == SessionEndReason::ReplacedByNewLaunch;
        const bool userStop = reason == SessionEndReason::StoppedByClient || reason == SessionEndReason::StoppedByHostUser;
        if (clientAlive && !replaced && !userStop) ReturnToLibrary(game.id, detail, errorOverride.value_or(ErrorFor(reason)));
        workerStage_ = WorkerStage::Exiting;
    };
    auto stopReason = [&] { return stopReason_.load(); };

    // R4.3: negotiate resolution & apply authorized Host display mode BEFORE launching the game
    // so the game initializes directly at the Client's matched resolution without black bars.
    HostConfig launchCfg;
    std::optional<net::ClientPreferencesMsg> launchPrefs;
    {
        std::lock_guard lock(mutex_);
        launchCfg = config_;
        launchPrefs = clientPrefs_;
    }
    const DisplayPolicy dispPolicy = BuildDisplayPolicy(launchCfg);
    const ClientStreamRequest streamReq = BuildStreamRequest(launchPrefs, launchCfg.video);
    {
        // R7.0: codec negotiation. Legacy clients (no CodecCaps) always get H.264, whatever host.conf says.
        const CodecChoice choice = ResolveLaunchCodec();
        sessionCodec_ = static_cast<std::uint8_t>(choice.codec);
        if (choice.overrideFellBack) {
            ORBIT_LOG_WARN("codec", "{}", choice.reason);
        } else {
            ORBIT_LOG_INFO("codec", "session codec {} ({})", CodecDisplayName(choice.codec), choice.reason);
        }
    }
    NegotiatedStreamPlan negotiatedPlan;
    if (displayManager_) {
        negotiatedPlan = displayManager_->Negotiate(launchCfg.video, dispPolicy, streamReq);
        {
            std::lock_guard lock(mutex_);
            lastPlan_ = negotiatedPlan;
        }
        ORBIT_LOG_INFO("display", "negotiated plan: req={}x{}@{} hostDisplay={}x{}@{}Hz encode={}x{}@{} {}kbps switch={} ({})",
                       negotiatedPlan.requestedWidth, negotiatedPlan.requestedHeight, negotiatedPlan.requestedFps,
                       negotiatedPlan.hostDisplayWidth, negotiatedPlan.hostDisplayHeight, negotiatedPlan.hostDisplayRefreshHz,
                       negotiatedPlan.encodeWidth, negotiatedPlan.encodeHeight, negotiatedPlan.encodeFps,
                       negotiatedPlan.encodeBitrateKbps, negotiatedPlan.willSwitchHostDisplay ? "yes" : "no",
                       negotiatedPlan.reason);
        if (negotiatedPlan.willSwitchHostDisplay) {
            if (auto dst = displayManager_->ApplySessionPlan(negotiatedPlan, dispPolicy); !dst) {
                ORBIT_LOG_WARN("display", "continuing with preserved Host display: {}", dst.error().Describe());
                negotiatedPlan.willSwitchHostDisplay = false;
            } else {
                const auto ddiag = displayManager_->DiagnosticsSnapshot();
                negotiatedPlan.willSwitchHostDisplay = ddiag.readbackVerified;
                if (ddiag.actualHostModeAfter.width > 0 && ddiag.actualHostModeAfter.height > 0) {
                    negotiatedPlan.hostDisplayWidth = ddiag.actualHostModeAfter.width;
                    negotiatedPlan.hostDisplayHeight = ddiag.actualHostModeAfter.height;
                    negotiatedPlan.hostDisplayRefreshHz = ddiag.actualHostModeAfter.refreshHz;
                }
            }
            std::lock_guard lock(mutex_);
            lastPlan_ = negotiatedPlan;
        }
    } else {
        negotiatedPlan.encodeWidth = launchCfg.video.width;
        negotiatedPlan.encodeHeight = launchCfg.video.height;
        negotiatedPlan.encodeFps = launchCfg.video.fps;
        negotiatedPlan.encodeBitrateKbps = launchCfg.video.bitrateKbps;
    }

    status(net::GameSessionState::LaunchingGame,
           std::format("Starting {}{}...", game.title, game.UsesSteam() ? " through Steam" : ""));
    auto procRes = GameSessionProcess::Start(game);
    if (!procRes) {
        std::optional<net::SessionError> errOverride;
        if (procRes.error().native == ERROR_ELEVATION_REQUIRED) errOverride = net::SessionError::WaitingForElevation;
        else if (procRes.error().native == ERROR_CANCELLED) errOverride = net::SessionError::ElevationRefused;
        finish(SessionEndReason::LaunchFailed, std::format("Could not start {}: {}", game.title, procRes.error().message), errOverride);
        return;
    }
    proc = std::shared_ptr<GameSessionProcess>(std::move(*procRes));
    {
        std::lock_guard lock(mutex_);
        if (proc->Mode() == GameLaunchMode::Attached && ownedGames_.contains(game.id)) proc->MarkOwnedByOrbit();
        if (proc->Mode() != GameLaunchMode::Attached) ownedGames_.insert(game.id);
        activeLaunchMode_ = std::string(ToString(proc->Mode()));
    }
    {
        std::lock_guard lock(pipeMutex_);
        activeProcess_ = proc;
    }

    // ---- wait for a stable, capturable game window --------------------------------
    status(net::GameSessionState::WaitingForGameWindow, std::format("Waiting for the {} window...", game.title));
    workerStage_ = WorkerStage::WaitingWindow;
    WindowStabilityGate gate(kWindowStableUs);
    const std::int64_t deadline = t0 + static_cast<std::int64_t>(game.launchTimeoutSec) * 1'000'000;
    std::int64_t emptySince = 0, nextProgress = NowUs() + 2'000'000;
    HWND gameHwnd = nullptr;
    while (!stop.stop_requested()) {
        proc->Refresh();
        const std::int64_t now = NowUs();
        if (!proc->IsAlive()) {
            if (emptySince == 0) {
                emptySince = now;
                ORBIT_LOG_INFO("session", "'{}': no tracked process alive; waiting up to {} s for a launcher hand-off",
                               game.title, kHandoffBeforeWindowUs / 1'000'000);
            }
            if (now - emptySince > kHandoffBeforeWindowUs || (proc->Mode() == GameLaunchMode::Attached)) {
                const auto e = proc->LastExit();
                finish(e && IsCrashExitCode(e->exitCode) ? SessionEndReason::GameCrashed : SessionEndReason::GameExitedBeforeWindow,
                       std::format("{} closed before showing a window", game.title));
                return;
            }
        } else {
            emptySince = 0;
        }
        const HWND cand = proc->SelectWindow(nullptr);
        if (auto stable = gate.Observe(cand ? std::optional<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(cand)) : std::nullopt, now)) {
            gameHwnd = reinterpret_cast<HWND>(*stable);
            break;
        }
        if (now > deadline) {
            finish(SessionEndReason::WindowTimeout,
                   std::format("No capturable {} window appeared within {} s. If the game opens a separate launcher, "
                               "set its real game executable (game_exe) or Steam AppID on the host.",
                               game.title, game.launchTimeoutSec));
            return;
        }
        if (now >= nextProgress) {
            nextProgress = now + 2'000'000;
            status(net::GameSessionState::WaitingForGameWindow,
                   std::format("Waiting for the {} window ({} s, {} process(es))...", game.title, (now - t0) / 1'000'000,
                               proc->TrackedCount()));
        }
        std::this_thread::sleep_for(250ms);
    }
    if (stop.stop_requested()) {
        finish(stopReason(), "stopped while waiting for the game window");
        return;
    }
    currentWindow_ = reinterpret_cast<std::uintptr_t>(gameHwnd);
    audioPid_ = proc->AudioRootPid();
    ORBIT_LOG_INFO("session", "'{}' window selected hwnd=0x{:X} after {:.1f}s (audio pid {})", game.title,
                   reinterpret_cast<std::uintptr_t>(gameHwnd), (NowUs() - t0) / 1e6, audioPid_.load());

    HostConfig cfg;
    {
        std::lock_guard lock(mutex_);
        cfg = config_;
    }

    CaptureEncodeOptions opts;
    opts.sourceKind = CaptureSourceKind::GameWindow;
    opts.displayIndex = cfg.displayIndex;
    opts.targetWindow = gameHwnd;
    opts.video = cfg.video;
    opts.video.codec = static_cast<VideoCodec>(sessionCodec_.load());  // R7.0 negotiated
    opts.video.width = negotiatedPlan.encodeWidth;
    opts.video.height = negotiatedPlan.encodeHeight;
    opts.video.fps = negotiatedPlan.encodeFps;
    opts.video.bitrateKbps = negotiatedPlan.encodeBitrateKbps;

    net::AbrConfig abrCfg = net::MakeAbrConfig(streamReq.adaptiveBitrate, negotiatedPlan.encodeBitrateKbps, opts.video.width,
                                               opts.video.height, opts.video.fps);
    net::AdaptiveBitrateController abr(abrCfg);
    if (abr.IsActive()) {
        opts.video.bitrateKbps = abr.CurrentBitrateKbps();
        ORBIT_LOG_INFO("abr", "adaptive bitrate active: start={} kbps, target={} kbps, min={} kbps",
                       abr.CurrentBitrateKbps(), abr.TargetBitrateKbps(), abrCfg.minBitrateKbps);
    }

    auto publishStreamConfig = [&](std::uint32_t currentKbps, std::uint32_t capW, std::uint32_t capH) {
        net::StreamConfigMsg sc;
        sc.codec = static_cast<std::uint8_t>(opts.video.codec);  // R7.0: H.264 / HEVC / AV1
        sc.width = static_cast<std::uint16_t>(opts.video.width);
        sc.height = static_cast<std::uint16_t>(opts.video.height);
        sc.fps = static_cast<std::uint16_t>(opts.video.fps);
        sc.bitrateKbps = currentKbps;
        sc.sourceWidth = static_cast<std::uint16_t>(capW);
        sc.sourceHeight = static_cast<std::uint16_t>(capH);
        sc.hostDisplayWidth = static_cast<std::uint16_t>(negotiatedPlan.hostDisplayWidth);
        sc.hostDisplayHeight = static_cast<std::uint16_t>(negotiatedPlan.hostDisplayHeight);
        sc.hostDisplayRefreshHz = static_cast<std::uint16_t>(negotiatedPlan.hostDisplayRefreshHz);
        sc.targetBitrateKbps = negotiatedPlan.encodeBitrateKbps;
        sc.currentBitrateKbps = currentKbps;
        if (negotiatedPlan.willSwitchHostDisplay) sc.flags |= net::kStreamFlagHostDisplayMatched;
        if (abr.IsActive()) sc.flags |= net::kStreamFlagAdaptiveBitrateActive;
        server_.SendStreamConfig(sc);
    };
    publishStreamConfig(opts.video.bitrateKbps, 0, 0);
    {
        DWORD pid = 0;
        ::GetWindowThreadProcessId(gameHwnd, &pid);
        gamePid_ = pid;
        bool elevatedAbove = false;
        std::string exe;
        if (HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            wchar_t path[MAX_PATH]{};
            DWORD n = MAX_PATH;
            if (::QueryFullProcessImageNameW(h, 0, path, &n)) {
                std::wstring_view p(path, n);
                const auto slash = p.find_last_of(L'\\');
                exe = platform::WideToUtf8(slash == std::wstring_view::npos ? p : p.substr(slash + 1));
            }
            auto elevated = [](HANDLE process) {
                HANDLE tok = nullptr;
                TOKEN_ELEVATION e{};
                DWORD len = 0;
                bool r = false;
                if (::OpenProcessToken(process, TOKEN_QUERY, &tok)) {
                    r = ::GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &len) && e.TokenIsElevated;
                    ::CloseHandle(tok);
                }
                return r;
            };
            elevatedAbove = elevated(h) && !elevated(::GetCurrentProcess());
            ::CloseHandle(h);
        }
        targetElevated_ = elevatedAbove;
        if (elevatedAbove) {
            ORBIT_LOG_WARN("input", "the game runs as administrator but the host does not: Windows (UIPI) blocks remote input. "
                                    "Run the game without elevation (the host must not be elevated to bypass this).");
        }
        std::lock_guard lock(mutex_);
        activeExeName_ = exe;
    }
    injector_.ResetCounters();
    opts.resolveWindow = [this]() -> HWND { return reinterpret_cast<HWND>(currentWindow_.load()); };
    opts.onCapturePaused = [&](bool paused) {
        if (paused && gameState_.load() == net::GameSessionState::Playing) {
            status(net::GameSessionState::Paused, "Game window minimized or unavailable");
        } else if (!paused && gameState_.load() == net::GameSessionState::Paused) {
            status(net::GameSessionState::Playing, game.title);
        }
    };
    opts.onHealthChanged = [&](CaptureHealth h, const std::string&) {
        if (h == CaptureHealth::SuspectedBlack) {
            server_.SendSessionStatus({gameState_.load(), game.id,
                                       "The game window is producing only black frames (loading screen, or capture blocked). "
                                       "Waiting and retrying capture.",
                                       net::SessionError::None});
        } else if (h == CaptureHealth::Stalled) {
            server_.SendSessionStatus({gameState_.load(), game.id, "No new frames from the game window; retrying capture.",
                                       net::SessionError::None});
        }
    };

    auto pipeRes = CaptureEncodePipeline::Create(opts);
    if (!pipeRes && opts.video.codec != VideoCodec::H264) {
        // R7.0: never lose the session to the newer codec: retry once with H.264 (StreamConfig follows opts).
        ORBIT_LOG_WARN("codec", "{} encoder unavailable ({}); falling back to H.264", CodecDisplayName(opts.video.codec),
                       pipeRes.error().message);
        opts.video.codec = VideoCodec::H264;
        sessionCodec_ = static_cast<std::uint8_t>(VideoCodec::H264);
        pipeRes = CaptureEncodePipeline::Create(opts);
    }
    if (!pipeRes) {
        finish(SessionEndReason::CaptureFailed,
               std::format("Cannot capture {}: {}", game.title, pipeRes.error().message));
        return;
    }
    std::shared_ptr<CaptureEncodePipeline> pipeline(std::move(*pipeRes));
    {
        std::lock_guard lock(pipeMutex_);
        activePipeline_ = pipeline;
    }

    auto targetValidator = [proc](HWND h) { return proc->IsTargetWindowForeground(h); };
    auto authorizedWindow = [proc](HWND h) { return proc->SelectWindow(h) == h; };
    injector_.SetActiveTarget(gameHwnd, targetValidator, authorizedWindow);
    {
        std::lock_guard lock(mutex_);
        gameState_ = net::GameSessionState::Playing;
        injector_.SetLocalPriorityMode(static_cast<input::LocalInputPriorityMode>(config_.localInputPriorityMode));
        if (config_.allowRemoteInput && !stop.stop_requested()) injector_.EnableByLocalUser();
        else injector_.DisableAndRelease();
    }
    server_.ResetVideoGate();
    status(net::GameSessionState::Playing, game.title);
    PublishInputDiagnostics();

    std::stop_source runStop;
    std::stop_callback linkStop(stop, [&runStop] { runStop.request_stop(); });
    std::atomic<SessionEndReason> naturalEnd{SessionEndReason::GameExited};

    std::jthread audioThread([this](std::stop_token ast) { RunGameAudio(ast); });
    std::jthread monitorThread([&](std::stop_token mst) {
        platform::SetCurrentThreadName(L"orbit-game-monitor");
        std::int64_t emptySinceUs = 0;
        HWND current = gameHwnd;
        std::uint32_t reportedWidth = 0, reportedHeight = 0, currentBitrate = opts.video.bitrateKbps;
        std::int64_t nextDiagUs = 0;
        std::uint64_t prevDroppedQueue =
            server_.Stats().framesDroppedQueueFull + server_.Stats().framesDroppedStale;
        net::ContentionHypothesis lastContention = net::ContentionHypothesis::None;
        std::uint64_t prevUdpIncomplete = 0, prevUdpRecovered = 0;  // R5.4: UDP feedback deltas for ABR
        while (!mst.stop_requested()) {
            std::this_thread::sleep_for(250ms);
            proc->Refresh();
            const std::int64_t now = NowUs();
            // R7.0 live bitrate / ABR from the client's Quick Overlay: NVENC reconfigures in place (no capture restart).
            if (const int abrOn = liveAbr_.exchange(-1); abrOn >= 0) {
                abrCfg.enabled = abrOn == 1;
                abrCfg.manualLock = abrOn != 1;
                abr.Configure(abrCfg);
                const auto kbps = abr.IsActive() ? abr.CurrentBitrateKbps() : abrCfg.maxBitrateKbps;
                pipeline->RequestBitrate(kbps);
                currentBitrate = kbps;
                ORBIT_LOG_INFO("abr", "live: adaptive bitrate {} ({} kbps)", abr.IsActive() ? "on" : "off", kbps);
                publishStreamConfig(currentBitrate, reportedWidth, reportedHeight);
            }
            if (const auto req = liveBitrateKbps_.exchange(0); req != 0) {
                const auto kbps = ClampLiveBitrateKbps(req, LiveBitrateCeilingKbps(cfg.video.bitrateKbps, cfg.maxClientBitrateKbps, opts.video.fps));
                abrCfg = net::MakeAbrConfig(abrCfg.enabled, kbps, opts.video.width, opts.video.height, opts.video.fps);
                negotiatedPlan.encodeBitrateKbps = kbps;
                if (abr.IsActive()) abr.Configure(abrCfg);
                const auto apply = abr.IsActive() ? std::min(abr.CurrentBitrateKbps(), kbps) : kbps;
                pipeline->RequestBitrate(apply);
                currentBitrate = apply;
                ORBIT_LOG_INFO("abr", "live bitrate from client -> {} kbps (requested {}, host max {})", apply, req,
                               LiveBitrateCeilingKbps(cfg.video.bitrateKbps, cfg.maxClientBitrateKbps, opts.video.fps));
                publishStreamConfig(currentBitrate, reportedWidth, reportedHeight);
            }
            if (!proc->IsAlive()) {
                injector_.ClearActiveTarget();
                current = nullptr;
                currentWindow_ = 0;
                if (emptySinceUs == 0) {
                    emptySinceUs = now;
                    ORBIT_LOG_INFO("session", "'{}': tracked processes ended; waiting {} s for a hand-off", game.title,
                                   kHandoffWhilePlayingUs / 1'000'000);
                }
                if (now - emptySinceUs > kHandoffWhilePlayingUs) {
                    const auto e = proc->LastExit();
                    naturalEnd = e && IsCrashExitCode(e->exitCode) ? SessionEndReason::GameCrashed : SessionEndReason::GameExited;
                    runStop.request_stop();
                    break;
                }
                continue;
            }
            emptySinceUs = 0;
            const HWND best = proc->SelectWindow(current);
            if (best != current) {
                if (best) {
                    ORBIT_LOG_INFO("session", "'{}': capture target 0x{:X} -> 0x{:X}", game.title,
                                   reinterpret_cast<std::uintptr_t>(current), reinterpret_cast<std::uintptr_t>(best));
                    injector_.SetActiveTarget(best, targetValidator, authorizedWindow);
                } else {
                    injector_.ClearActiveTarget();
                }
                current = best;
                currentWindow_ = reinterpret_cast<std::uintptr_t>(best);
            }
            if (const DWORD apid = proc->AudioRootPid(); apid != 0 && apid != audioPid_.load()) {
                ORBIT_LOG_INFO("session", "'{}': audio source pid {} -> {}", game.title, audioPid_.load(), apid);
                audioPid_ = apid;
            }
            if (!injector_.CheckFocusAndCleanup()) {
                if (auto gp = Gamepads()) gp->NeutralizeAll();  // R6.0: focus lost / input gated
            }
            if (now >= nextDiagUs) {
                nextDiagUs = now + 1'000'000;
                PublishInputDiagnostics();
                // R5.1: feed separated network RTT/jitter, send-queue age, and encoder
                // telemetry into AdaptiveBitrateController and bottleneck classification.
                const auto srvStats = server_.Stats();
                const auto pipeStats = pipeline->Stats();
                net::AbrSample sample;
                sample.rttMs = srvStats.rttMs;
                sample.jitterMs = srvStats.networkJitterMs;
                sample.sendLatencyMs = srvStats.lastSendMs;
                sample.encodeLatencyMs = pipeStats.encodeMs.avgMs;
                sample.sendQueueDepth = srvStats.queueDepth;
                sample.oldestQueuedFrameAgeMs = srvStats.oldestQueuedFrameAgeMs;
                sample.appQueueLatencyMs = srvStats.avgQueueWaitMs;
                const std::uint64_t totalDroppedQueue =
                    srvStats.framesDroppedQueueFull + srvStats.framesDroppedStale;
                sample.droppedQueueFullDelta =
                    totalDroppedQueue >= prevDroppedQueue ? (totalDroppedQueue - prevDroppedQueue) : 0;
                prevDroppedQueue = totalDroppedQueue;
                if (srvStats.transport == net::UdpTransportState::UdpActive && srvStats.udp.feedbackReports > 0) {
                    const auto& fb = srvStats.udp.feedback;
                    const std::uint64_t recovered = fb.fecRecovered + fb.nackRecoveredFragments;
                    sample.udpActive = true;
                    sample.udpLossPct = srvStats.udp.feedbackLossPct;
                    sample.udpUnrecoveredFramesDelta = fb.framesIncomplete >= prevUdpIncomplete ? fb.framesIncomplete - prevUdpIncomplete : 0;
                    sample.udpRecoveredDelta = recovered >= prevUdpRecovered ? recovered - prevUdpRecovered : 0;
                    prevUdpIncomplete = fb.framesIncomplete;
                    prevUdpRecovered = recovered;
                } else {
                    prevUdpIncomplete = 0;  // a new UDP session restarts the client counters
                    prevUdpRecovered = 0;
                }

                net::PipelineBottleneckSample bs;
                bs.targetFps = opts.video.fps;
                bs.captureFps = pipeStats.captureFps;
                bs.encodedFps = pipeStats.encodedFps;
                bs.receivedFps = srvStats.client.receivedFpsX100 / 100.0;
                bs.decodedFps = srvStats.client.decodedFpsX100 / 100.0;
                bs.renderedFps = srvStats.client.renderedFpsX100 / 100.0;
                bs.rttMs = sample.rttMs;
                bs.jitterMs = sample.jitterMs;
                bs.encodeMs = sample.encodeLatencyMs;
                bs.decodeMs = srvStats.client.decodeUsAvg / 1000.0;
                bs.sendQueueDepth = srvStats.queueDepth;
                bs.oldestQueuedFrameAgeMs = srvStats.oldestQueuedFrameAgeMs;
                bs.droppedQueueFramesDelta = sample.droppedQueueFullDelta;
                bottleneck_.store(net::ClassifyPipelineBottleneck(bs), std::memory_order_relaxed);

                const auto contention = net::AnalyzeContention(sample, opts.video.fps);
                if (contention != lastContention) {
                    lastContention = contention;
                    if (contention != net::ContentionHypothesis::None) {
                        ORBIT_LOG_WARN("perf", "resource contention hypothesis: {} (encode={:.1f}ms rtt={:.1f}ms drops={})",
                                       net::ToString(contention), sample.encodeLatencyMs, sample.rttMs, sample.droppedQueueFullDelta);
                    }
                }
                if (abr.IsActive()) {
                    const auto decision = abr.Tick(sample);
                    if (decision.changed) {
                        ORBIT_LOG_INFO("abr", "reconfiguring NVENC bitrate -> {} kbps ({})", decision.currentBitrateKbps,
                                       net::ToString(decision.reason));
                        pipeline->RequestBitrate(decision.currentBitrateKbps);
                        currentBitrate = decision.currentBitrateKbps;
                        reportedWidth = 0;
                    }
                }
                if (pipeStats.sourceWidth && pipeStats.sourceHeight &&
                    (reportedWidth != pipeStats.sourceWidth || reportedHeight != pipeStats.sourceHeight)) {
                    reportedWidth = pipeStats.sourceWidth;
                    reportedHeight = pipeStats.sourceHeight;
                    publishStreamConfig(currentBitrate, reportedWidth, reportedHeight);
                }
            }
        }
    });

    workerStage_ = WorkerStage::Streaming;
    auto runSt = pipeline->Run(runStop.get_token(), [this](encoder::EncodedFrame&& f) { server_.OfferFrame(std::move(f)); });

    workerStage_ = WorkerStage::StoppingCapture;
    monitorThread.request_stop();
    monitorThread.join();
    audioThread.request_stop();
    audioThread.join();

    // R5.4.4: release the WGC capture session, the NVENC encoder and the D3D device NOW, while the game window
    // still exists. R5.4.3 destroyed them only when this function returned, after CloseGame() had terminated the
    // game; the field close-and-disconnect hang (UDP-GCM, 19/12 14:35:50Z) froze right after "terminated pid=...".
    // The lab probe (GpuCadence.R544PipelineTeardownAroundTerminatedGameProcess) did not hang in either order, so
    // this ordering is defensive; workerStage_ names the step in host.log if a stop ever blocks again.
    workerStage_ = WorkerStage::ReleasingCapture;
    {
        const std::int64_t r0 = NowUs();
        {
            std::lock_guard lock(pipeMutex_);
            activePipeline_.reset();  // PipelineStats() reads under this lock: no other owner after this
        }
        pipeline.reset();
        const std::int64_t tookUs = NowUs() - r0;
        if (tookUs > 500'000) ORBIT_LOG_WARN("session", "capture pipeline release took {:.1f}s", tookUs / 1e6);
    }

    if (stop.stop_requested()) {
        finish(stopReason(), "");
    } else if (!runSt) {
        finish(SessionEndReason::CaptureFailed, std::format("Capture of {} failed: {}", game.title, runSt.error().message));
    } else {
        finish(naturalEnd.load(),
               naturalEnd.load() == SessionEndReason::GameCrashed ? std::format("{} crashed", game.title)
                                                                   : std::format("{} was closed", game.title));
    }
}

void GameSessionCoordinator::RunGameAudio(std::stop_token stop) {
    platform::SetCurrentThreadName(L"orbit-game-audio");
    platform::ComScope com;

    auto enc = audio::OpusAudioEncoder::Create(128000);
    if (!enc) {
        ORBIT_LOG_WARN("audio", "Opus encoder init failed: {}", enc.error().Describe());
        return;
    }
    constexpr std::size_t kFrameFloats = audio::kOpusFrameSamplesPerChannel * audio::kOpusChannels;
    bool reportedUnavailable = false;

    // Follows the game's audio root process: when Steam / a launcher hands off to the real game
    // process, capture is rebuilt on the new process tree. Never captures system-wide audio.
    struct Restore {  // R9.0: every way out of this thread gives the Host its sound back
        audio::HostAudioControl* c;
        ~Restore() { if (c) c->Restore(); }
    } restore{hostAudio_.get()};
    while (!stop.stop_requested()) {
        const std::uint32_t pid = audioPid_.load();
        if (pid == 0) {
            std::this_thread::sleep_for(100ms);
            continue;
        }
        std::unique_ptr<audio::ProcessLoopbackCapture> cap;
        for (int attempt = 0; attempt < 3 && !stop.stop_requested() && audioPid_.load() == pid; ++attempt) {
            auto res = audio::ProcessLoopbackCapture::Create(pid);
            if (res) {
                cap = std::move(*res);
                break;
            }
            ORBIT_LOG_WARN("audio", "process-loopback capture for pid {} attempt {} failed (no system fallback): {}", pid,
                           attempt + 1, res.error().Describe());
            std::this_thread::sleep_for(400ms);
        }
        if (!cap) {
            if (!reportedUnavailable && !stop.stop_requested()) {
                reportedUnavailable = true;
                server_.SendSessionStatus({gameState_.load(), "", "Game audio is unavailable; video continues without sound.",
                                           net::SessionError::AudioUnavailable});
            }
            while (!stop.stop_requested() && audioPid_.load() == pid) std::this_thread::sleep_for(200ms);
            continue;
        }

        server_.SendAudioConfig(net::AudioConfigMsg{1, audio::kOpusSampleRate, audio::kOpusChannels, audio::kOpusFrameMs});
        std::vector<float> accum;
        accum.reserve(kFrameFloats * 2);
        std::stop_source inner;
        std::stop_callback link(stop, [&inner] { inner.request_stop(); });
        std::atomic<bool> delivering{false};  // the Host is muted only once this capture really runs
        std::jthread watch([&](std::stop_token wst) {
            platform::ComScope wcom;
            auto lastMute = audio::HostMuteState::Off;
            for (int i = 0; !wst.stop_requested() && !inner.stop_requested(); ++i) {
                if (audioPid_.load() != pid) {
                    inner.request_stop();
                    break;
                }
                if (hostAudio_ && i % 5 == 0) {
                    bool want = false;
                    {
                        std::lock_guard lock(mutex_);
                        want = config_.muteHostAudio;
                    }
                    const auto ms = hostAudio_->Update(want && delivering.load());
                    if (ms != lastMute) ORBIT_LOG_INFO("audio", "Host sound: {}", audio::ToString(ms));
                    lastMute = ms;
                }
                std::this_thread::sleep_for(200ms);
            }
        });
        auto st = cap->Run(inner.get_token(), [&](audio::AudioPacket&& pkt) {
            if (pkt.samples.empty()) return;
            delivering = true;
            accum.insert(accum.end(), pkt.samples.begin(), pkt.samples.end());
            while (accum.size() >= kFrameFloats) {
                auto opus = (*enc)->Encode(std::span<const float>(accum.data(), kFrameFloats));
                accum.erase(accum.begin(), accum.begin() + static_cast<std::ptrdiff_t>(kFrameFloats));
                if (opus && !opus->empty()) {
                    server_.OfferAudioFrame(OutboundAudioFrame{audioSeq_++, pkt.timestampUs, std::move(*opus)});
                }
            }
        });
        watch.request_stop();
        watch.join();
        if (!st && !stop.stop_requested()) {
            if (hostAudio_) hostAudio_->Restore();  // audible again until a capture runs
            ORBIT_LOG_WARN("audio", "process-loopback (pid {}) stopped: {}", pid, st.error().Describe());
            std::this_thread::sleep_for(500ms);
        }
    }
}

}  // namespace orbit::host

namespace orbit::host {

void GameSessionCoordinator::SetClientCodecCaps(const net::CodecCapsMsg& caps) {
    std::lock_guard lock(mutex_);
    clientCodecCaps_ = caps;
}

CodecChoice GameSessionCoordinator::ResolveLaunchCodec() const {
    std::lock_guard lock(mutex_);
    if (!clientCodecCaps_) return CodecChoice{VideoCodec::H264, false, "legacy client (no codec negotiation)"};
    return SelectCodec(hostEncodeMask_.load(), clientCodecCaps_->mask, static_cast<CodecPreference>(clientCodecCaps_->preference));
}

void GameSessionCoordinator::SetClientPreferences(const net::ClientPreferencesMsg& prefs) {
    std::lock_guard lock(mutex_);
    // R7.0: while a game is Playing, a bitrate / ABR change is applied live by the session monitor.
    if (gameState_.load() == net::GameSessionState::Playing) {
        const auto change = DiffLivePreferences(clientPrefs_, prefs);
        if (change.bitrateKbps != 0) liveBitrateKbps_ = change.bitrateKbps;
        if (change.adaptiveBitrate >= 0) liveAbr_ = change.adaptiveBitrate;
        if (change.Any()) {
            ORBIT_LOG_INFO("session", "live client preferences: bitrate={} kbps abr={}", change.bitrateKbps, change.adaptiveBitrate);
        }
    }
    clientPrefs_ = prefs;
}

RestoreOutcome GameSessionCoordinator::RestoreDisplayNow(bool force) {
    if (!displayManager_) return RestoreOutcome::NotNeeded;
    auto r = displayManager_->Restore(force);
    if (r == RestoreOutcome::NotNeeded) r = displayManager_->RecoverFromCrashRecord(force);
    return r;
}

std::optional<NegotiatedStreamPlan> GameSessionCoordinator::LastNegotiatedPlan() const {
    std::lock_guard lock(mutex_);
    return lastPlan_;
}

DisplayMatchDiagnostics GameSessionCoordinator::DisplayDiagnostics() const {
    if (!displayManager_) return {};
    return displayManager_->DiagnosticsSnapshot();
}

net::InputDiagnosticsMsg GameSessionCoordinator::InputDiagnostics() const {
    const bool running = gameState_.load() == net::GameSessionState::Playing ||
                         gameState_.load() == net::GameSessionState::Paused;
    const auto c = injector_.Counters();
    net::InputDiagnosticsMsg m;
    m.state = injector_.CurrentState(running, targetElevated_.load(), 0, &m.generation);
    m.received = c.received;
    m.accepted = c.accepted;
    m.injected = c.injected;
    m.injectFailures = c.injectFailures;
    m.rejectedDisabled = c.rejectedDisabled;
    m.rejectedFocus = c.rejectedFocus;
    m.rejectedShortcut = c.rejectedShortcut;
    m.rejectedRate = c.rejectedRate;
    m.rejectedInvalid = c.rejectedInvalid;
    m.rejectedLocked = c.rejectedLocked;
    m.rejectedLocalPriority = c.rejectedLocalPriority;
    m.targetPid = running ? gamePid_.load() : 0;
    m.targetElevated = targetElevated_.load() ? 1 : 0;
    if (running) {
        std::lock_guard lock(mutex_);
        m.targetExe = activeExeName_;
    }
    return m;
}

void GameSessionCoordinator::PublishInputDiagnostics() {
    std::lock_guard publication(inputPublicationMutex_);
    const auto m = InputDiagnostics();
    static std::atomic<std::uint8_t> lastLogged{0xFF};
    if (lastLogged.exchange(static_cast<std::uint8_t>(m.state)) != static_cast<std::uint8_t>(m.state)) {
        ORBIT_LOG_INFO("input", "remote input state: {} (received {}, accepted {}, injected {}, refused-by-windows {}, "
                                "rejected: disabled {} focus {} shortcut {} rate {} invalid {})",
                       net::ToString(m.state), m.received, m.accepted, m.injected, m.injectFailures, m.rejectedDisabled,
                       m.rejectedFocus, m.rejectedShortcut, m.rejectedRate, m.rejectedInvalid);
    }
    server_.SendInputDiagnostics(m);
    PublishGamepadStatus();  // R6.0: gamepad backend state + counters (only to gamepad-capable clients)
}

}  // namespace orbit::host

namespace orbit::host {

std::shared_ptr<input::VirtualGamepadManager> GameSessionCoordinator::Gamepads() const {
    std::lock_guard lock(gamepadMutex_);
    return gamepads_;
}

input::GamepadGate GameSessionCoordinator::CurrentGamepadGate() const {
    if (!connectionReadyForInput_.load() || gameState_.load() != net::GameSessionState::Playing) return input::GamepadGate::Disabled;
    return injector_.GamepadGateNow(NowUs());
}

void GameSessionCoordinator::OnRemoteGamepad(const net::GamepadStateV2Msg& state) {
    auto gp = Gamepads();
    if (!gp) return;
    const auto gate = CurrentGamepadGate();
    const auto before = gp->Counters().connectedSlots;
    const auto result = gp->Apply(state, gate, NowUs());
    static std::atomic<int> lastLoggedGate{-1};
    if (result == input::VirtualGamepadManager::Result::RejectedGate &&
        lastLoggedGate.exchange(static_cast<int>(gate)) != static_cast<int>(gate)) {
        ORBIT_LOG_INFO("gamepad", "controller input rejected and virtual pads neutralised: {}", input::ToString(gate));
    } else if (result == input::VirtualGamepadManager::Result::Injected) {
        lastLoggedGate = -1;
    }
    if (gp->Counters().connectedSlots != before) Enqueue({CommandKind::InputChanged, {}});  // status to the client
}

void GameSessionCoordinator::OnGamepadMalformed() {
    if (auto gp = Gamepads()) gp->CountMalformed();
}

void GameSessionCoordinator::OnClientGamepadSupport(bool supported) {
    if (supported) Enqueue({CommandKind::InputChanged, {}});  // send the backend state right away
}

input::GamepadCounters GameSessionCoordinator::GamepadStats() const {
    auto gp = Gamepads();
    return gp ? gp->Counters() : input::GamepadCounters{};
}

bool GameSessionCoordinator::GamepadBackendAvailable() const {
    auto gp = Gamepads();
    return gp && gp->BackendAvailable();
}

std::string GameSessionCoordinator::GamepadBackendStatus() const {
    auto gp = Gamepads();
    return gp ? gp->BackendStatus() : "no backend";
}

void GameSessionCoordinator::PublishGamepadStatus() {
    auto gp = Gamepads();
    if (!gp || !server_.ClientSupportsGamepad()) return;
    server_.SendGamepadHostStatus(gp->HostStatus(CurrentGamepadGate()));
}

void GameSessionCoordinator::SetGamepadBackendForTesting(std::unique_ptr<input::IVirtualGamepadBackend> backend) {
    auto next = std::make_shared<input::VirtualGamepadManager>(std::move(backend));
    next->SetRumbleHandler([this](const net::GamepadRumbleMsg& r) { server_.SendGamepadRumble(r); });
    std::shared_ptr<input::VirtualGamepadManager> old;
    {
        std::lock_guard lock(gamepadMutex_);
        old = std::exchange(gamepads_, std::move(next));
    }
    if (old) old->UnplugAll();
}

void GameSessionCoordinator::SetInputTargetForTesting(HWND window, input::InputInjector::TargetValidator foregroundValidator) {
    injector_.SetSinkForTesting([](const INPUT&) -> UINT { return 1; }, true);
    injector_.SetActiveTarget(window, std::move(foregroundValidator));
    bool allow = false;
    {
        std::lock_guard lock(mutex_);
        allow = config_.allowRemoteInput;
    }
    if (allow) injector_.EnableByLocalUser();
    Enqueue({CommandKind::InputChanged, {}});
}

}  // namespace orbit::host
