#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "core/Clock.h"
#include "host/DisplayManager.h"
#include "host/GameSessionCoordinator.h"
#include "host/StreamServer.h"
#include "library/GameLibrary.h"
#include "network/Handshake.h"
#include "network/Socket.h"
#include "security/Handshake.h"

using namespace orbit;
using namespace std::chrono_literals;

namespace {

class SimulatedDisplayBackend final : public host::IDisplayBackend {
public:
    std::vector<host::MonitorDescriptor> monitors;
    mutable std::mutex mu;
    std::vector<std::pair<std::wstring, host::DisplayMode>> history;

    std::vector<host::MonitorDescriptor> EnumerateMonitors() override {
        std::lock_guard lock(mu);
        return monitors;
    }

    std::optional<host::DisplayMode> GetCurrentMode(const std::wstring& deviceName) override {
        std::lock_guard lock(mu);
        for (const auto& m : monitors) {
            if (m.deviceName == deviceName) return m.current;
        }
        return std::nullopt;
    }

    Status ApplyTemporaryMode(const std::wstring& deviceName, const host::DisplayMode& mode) override {
        std::lock_guard lock(mu);
        for (auto& m : monitors) {
            if (m.deviceName == deviceName) {
                m.current = mode;
                history.emplace_back(deviceName, mode);
                return Ok();
            }
        }
        return MakeError(ErrorCode::Unavailable, "monitor not found");
    }

    std::size_t HistoryCount() const {
        std::lock_guard lock(mu);
        return history.size();
    }
};

std::shared_ptr<SimulatedDisplayBackend> MakeSimulatedMonitors() {
    auto b = std::make_shared<SimulatedDisplayBackend>();
    host::MonitorDescriptor m1;
    m1.deviceName = L"\\\\.\\DISPLAY1";
    m1.friendlyName = L"Simulated RTX Primary";
    m1.primary = true;
    m1.current = {2560, 1440, 144, 32};
    m1.supportedModes = {
        {2560, 1440, 144, 32}, {1920, 1080, 60, 32}, {1366, 768, 60, 32},
        {1280, 1024, 60, 32},  {1280, 720, 60, 32},
    };
    host::MonitorDescriptor m2;
    m2.deviceName = L"\\\\.\\DISPLAY2";
    m2.friendlyName = L"Simulated Secondary";
    m2.primary = false;
    m2.current = {1920, 1080, 60, 32};
    m2.supportedModes = {{1920, 1080, 60, 32}};
    b->monitors = {m1, m2};
    return b;
}

template <typename Pred>
bool WaitUntil(Pred&& pred, std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(15ms);
    }
    return pred();
}

}  // namespace

// Verifies the real GameSessionCoordinator runtime path:
// 1. ClientPreferencesMsg (1366x768 + MatchHostDisplay) negotiates and switches the mocked Host monitor
//    BEFORE GameSessionProcess::Start() is attempted.
// 2. When launch fails cleanly (invalid dummy executable, no real game launched), finish() restores
//    the Host monitor back to 2560x1440@144Hz and removes the crash-recovery record.
TEST(R431Integration, CoordinatorSwitchesBeforeLaunchAndRestoresOnFailure) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());

    auto backend = MakeSimulatedMonitors();
    const auto recPath = std::filesystem::temp_directory_path() / "orbit_r431_coord_test.conf";
    const auto fakeExe = std::filesystem::temp_directory_path() / "orbit_r431_unrunnable.exe";
    std::error_code ec;
    std::filesystem::remove(recPath, ec);
    {
        // A tiny non-PE file satisfies file-existence validation but fails CreateProcessW cleanly
        // (ERROR_BAD_EXE_FORMAT), exercising the full pre-launch switch + launch-failure restore path
        // without ever launching a real process or touching the physical display.
        std::ofstream f(fakeExe, std::ios::binary | std::ios::trunc);
        f << "not-a-real-pe";
    }

    auto lib = std::make_shared<library::GameLibrary>();
    std::mutex libMu;
    library::GameEntry g;
    g.id = "sim-game";
    g.title = "Simulated Game";
    g.executablePath = fakeExe.wstring();
    g.remoteEnabled = true;
    ASSERT_TRUE(lib->AddGame(g).has_value());

    HostConfig cfg;
    cfg.port = 47961;
    cfg.useTls = false;
    cfg.allowLan = false;
    cfg.requireConsentPrompt = false;
    cfg.allowRemoteDisplaySwitch = true;
    cfg.displayMatchMode = static_cast<std::uint8_t>(host::DisplayMatchMode::MatchClient);
    cfg.autoRestoreDisplay = true;

    auto code = security::SessionCode::Generate();
    ASSERT_TRUE(code.has_value());
    host::StreamServer server(cfg, *code, {});
    server.SetHostMode(host::HostMode::GameOnly);

    auto dm = std::make_shared<host::DisplayManager>(backend, recPath);
    host::GameSessionCoordinator coord(cfg, server, lib, libMu, dm);

    net::ClientPreferencesMsg prefs;
    prefs.maxWidth = 1366;
    prefs.maxHeight = 768;
    prefs.maxFps = 60;
    prefs.maxBitrateKbps = 10000;
    prefs.requestedWidth = 1366;
    prefs.requestedHeight = 768;
    prefs.requestedFps = 60;
    prefs.requestedBitrateKbps = 10000;
    prefs.flags = net::kPrefFlagMatchHostDisplay | net::kPrefFlagAdaptiveBitrate;

    coord.OnClientConnected();
    coord.SetClientPreferences(prefs);
    coord.RequestLaunchGame("sim-game");

    // Wait until the mocked backend has recorded both switch (1366x768) and restore (2560x1440).
    ASSERT_TRUE(WaitUntil([&] { return backend->HistoryCount() >= 2; }));

    {
        std::lock_guard lock(backend->mu);
        ASSERT_GE(backend->history.size(), 2u);
        EXPECT_EQ(backend->history[0].first, L"\\\\.\\DISPLAY1");
        EXPECT_EQ(backend->history[0].second.width, 1366u);
        EXPECT_EQ(backend->history[0].second.height, 768u);
        EXPECT_EQ(backend->history[1].first, L"\\\\.\\DISPLAY1");
        EXPECT_EQ(backend->history[1].second.width, 2560u);
        EXPECT_EQ(backend->history[1].second.height, 1440u);
        EXPECT_EQ(backend->monitors[1].current.width, 1920u);  // DISPLAY2 untouched
    }

    const auto plan = coord.LastNegotiatedPlan();
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->willSwitchHostDisplay);
    EXPECT_EQ(plan->encodeWidth, 1366u);
    EXPECT_EQ(plan->encodeHeight, 768u);
    EXPECT_FALSE(std::filesystem::exists(recPath));

    coord.Shutdown();
    std::filesystem::remove(fakeExe, ec);
}

// Verifies Host policy enforcement: when allowRemoteDisplaySwitch is false (default),
// GameSessionCoordinator negotiates the requested encode resolution but NEVER switches the monitor.
TEST(R431Integration, CoordinatorRespectsDisabledHostDisplayPolicy) {
    auto backend = MakeSimulatedMonitors();
    const auto fakeExe = std::filesystem::temp_directory_path() / "orbit_r431_policy_test.exe";
    std::error_code ec;
    {
        std::ofstream f(fakeExe, std::ios::binary | std::ios::trunc);
        f << "not-a-real-pe";
    }

    auto lib = std::make_shared<library::GameLibrary>();
    std::mutex libMu;
    library::GameEntry g;
    g.id = "policy-game";
    g.title = "Policy Game";
    g.executablePath = fakeExe.wstring();
    g.remoteEnabled = true;
    ASSERT_TRUE(lib->AddGame(g).has_value());

    HostConfig cfg;
    cfg.useTls = false;
    cfg.allowRemoteDisplaySwitch = false;  // Default safe policy
    auto code = security::SessionCode::Generate();
    ASSERT_TRUE(code.has_value());
    host::StreamServer server(cfg, *code, {});
    auto dm = std::make_shared<host::DisplayManager>(backend);
    host::GameSessionCoordinator coord(cfg, server, lib, libMu, dm);

    net::ClientPreferencesMsg prefs;
    prefs.requestedWidth = 1280;
    prefs.requestedHeight = 1024;
    prefs.requestedFps = 60;
    prefs.flags = net::kPrefFlagMatchHostDisplay;

    coord.OnClientConnected();
    coord.SetClientPreferences(prefs);
    coord.RequestLaunchGame("policy-game");

    ASSERT_TRUE(WaitUntil([&] { return coord.LastNegotiatedPlan().has_value(); }));
    const auto plan = coord.LastNegotiatedPlan();
    EXPECT_FALSE(plan->willSwitchHostDisplay);
    EXPECT_EQ(plan->encodeWidth, 1280u);
    EXPECT_EQ(plan->encodeHeight, 1024u);
    EXPECT_EQ(backend->HistoryCount(), 0u);  // Zero physical/mocked display switches

    coord.Shutdown();
    std::filesystem::remove(fakeExe, ec);
}

// Verifies reconnect grace period cancellation and Host shutdown restoration inside GameSessionCoordinator.
TEST(R431Integration, CoordinatorPreservesGracePeriodAndRestoresOnShutdown) {
    auto backend = MakeSimulatedMonitors();
    auto lib = std::make_shared<library::GameLibrary>();
    std::mutex libMu;

    HostConfig cfg;
    cfg.useTls = false;
    cfg.allowRemoteDisplaySwitch = true;
    cfg.displayMatchMode = static_cast<std::uint8_t>(host::DisplayMatchMode::MatchClient);
    cfg.autoRestoreDisplay = true;
    cfg.displayReconnectGraceSeconds = 20;

    auto code = security::SessionCode::Generate();
    ASSERT_TRUE(code.has_value());
    host::StreamServer server(cfg, *code, {});
    auto dm = std::make_shared<host::DisplayManager>(backend);

    // Pre-switch via DisplayManager (simulating an active game session).
    host::DisplayPolicy pol;
    pol.allowRemoteDisplaySwitch = true;
    pol.mode = host::DisplayMatchMode::MatchClient;
    const auto plan = dm->Negotiate(cfg.video, pol, {1920, 1080, 60, 15000, VideoCodec::H264, true, false});
    ASSERT_TRUE(dm->ApplySessionPlan(plan, pol).has_value());
    EXPECT_EQ(backend->GetCurrentMode(L"\\\\.\\DISPLAY1")->width, 1920u);

    host::GameSessionCoordinator coord(cfg, server, lib, libMu, dm);
    coord.OnClientDisconnected();
    ASSERT_TRUE(WaitUntil([&] { return dm->StatusSnapshot().pendingGraceRestore; }));
    EXPECT_EQ(backend->GetCurrentMode(L"\\\\.\\DISPLAY1")->width, 1920u);  // Not thrashed during grace

    // Client reconnects within grace -> grace cancelled.
    coord.OnClientConnected();
    ASSERT_TRUE(WaitUntil([&] { return !dm->StatusSnapshot().pendingGraceRestore; }));
    EXPECT_EQ(backend->GetCurrentMode(L"\\\\.\\DISPLAY1")->width, 1920u);

    // Host shutdown -> restores original 2560x1440 synchronously.
    coord.Shutdown();
    EXPECT_EQ(backend->GetCurrentMode(L"\\\\.\\DISPLAY1")->width, 2560u);
    EXPECT_EQ(backend->GetCurrentMode(L"\\\\.\\DISPLAY1")->height, 1440u);
}

// Verifies StreamServer::SendStreamConfig delivers updated R4.3 StreamConfigMsg mid-session
// over a real authenticated loopback TCP connection.
TEST(R431Integration, StreamServerSendsUpdatedStreamConfigMidSession) {
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());

    HostConfig cfg;
    cfg.port = 47962;
    cfg.useTls = false;
    cfg.allowLan = false;
    cfg.requireConsentPrompt = false;
    auto code = security::SessionCode::Generate();
    ASSERT_TRUE(code.has_value());

    std::atomic<bool> started{false};
    host::StreamServerCallbacks cbs;
    cbs.onStreamingStarted = [&] { started = true; };
    host::StreamServer server(cfg, *code, std::move(cbs));
    server.SetHostMode(host::HostMode::GameOnly);
    server.SetStreamConfig({1, 1920, 1080, 60, 15000, 2560, 1440});
    ASSERT_TRUE(server.Start().has_value());

    auto sock = net::TcpSocket::ConnectLoopback("127.0.0.1", cfg.port, 3000);
    ASSERT_TRUE(sock.has_value());
    net::MessageChannel ch(std::move(*sock));
    auto hs = net::RunClientHandshake(ch, *code, "r431-client", 3000, 3000);
    ASSERT_TRUE(hs.has_value());
    ASSERT_TRUE(WaitUntil([&] { return started.load(); }));

    // Push an updated R4.3 StreamConfigMsg mid-session (e.g. after display match + ABR step).
    net::StreamConfigMsg updated;
    updated.codec = 1;
    updated.width = 1366;
    updated.height = 768;
    updated.fps = 60;
    updated.bitrateKbps = 9600;
    updated.sourceWidth = 1366;
    updated.sourceHeight = 768;
    updated.hostDisplayWidth = 1366;
    updated.hostDisplayHeight = 768;
    updated.hostDisplayRefreshHz = 60;
    updated.targetBitrateKbps = 12000;
    updated.currentBitrateKbps = 9600;
    updated.flags = net::kStreamFlagHostDisplayMatched | net::kStreamFlagAdaptiveBitrateActive;
    server.SendStreamConfig(updated);

    bool gotUpdated = false;
    for (int i = 0; i < 10 && !gotUpdated; ++i) {
        auto m = ch.Receive(500);
        ASSERT_TRUE(m.has_value());
        if (!*m) continue;
        if ((*m)->header.type == net::MessageType::StreamConfig) {
            auto sc = net::DecodeStreamConfig((*m)->payload);
            ASSERT_TRUE(sc.has_value());
            EXPECT_EQ(sc->hostDisplayWidth, 1366u);
            EXPECT_EQ(sc->hostDisplayHeight, 768u);
            EXPECT_EQ(sc->currentBitrateKbps, 9600u);
            EXPECT_EQ(sc->flags, updated.flags);
            gotUpdated = true;
        }
    }
    EXPECT_TRUE(gotUpdated);
    server.Stop();
}
