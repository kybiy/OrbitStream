// OrbitStreamHost: game-only remote play host (Windows Graphics Capture +
// NVENC H.264 + process-loopback Opus + Schannel TLS), with optional explicit
// desktop-diagnostic mode.
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "core/CommandLine.h"
#include "core/Version.h"
#include "core/Config.h"
#include "core/Locale.h"
#include "core/Log.h"
#include "diagnostics/GpuUsage.h"
#include "encoder/NvencEncoder.h"
#include "host/ConsentPrompt.h"
#include "host/GameSessionCoordinator.h"
#include "security/Invitation.h"
#include "host/HostWindow.h"
#include "host/StreamServer.h"
#include "library/GameLibrary.h"
#include "network/Socket.h"
#include "orbit/Version.h"
#include "platform/Console.h"
#include "platform/D3D11.h"
#include "platform/ProcessMetrics.h"
#include "platform/Win32.h"
#include "security/PairedDevices.h"
#include "security/Tls.h"

using namespace orbit;
using namespace std::chrono_literals;

namespace {

std::atomic<bool> g_quitRequested{false};

BOOL WINAPI ConsoleHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        g_quitRequested = true;
        return TRUE;
    }
    return FALSE;
}

void PrintUsage() {
    std::fprintf(stderr,
        "OrbitStreamHost %s — Game-Only Remote Play (R3)\n\n"
        "usage: OrbitStreamHost [options]\n"
        "  --config FILE            key = value settings file (see config\\host.example.conf)\n"
        "  --games-file FILE        authorised game library file (games.conf)\n"
        "  --display N              display index (see --list-displays)          [0]\n"
        "  --width W --height H     encoded resolution                           [1920x1080]\n"
        "  --fps F                  target frame rate                            [60]\n"
        "  --bitrate KBPS|PRESET    low|medium|high|ultra or kbps                [high = 20000]\n"
        "  --keyframe-interval N    frames between IDR frames, 0 = on demand     [0]\n"
        "  --encoder nvenc          hardware encoder backend                     [nvenc]\n"
        "  --port P                 TCP port                                     [47900]\n"
        "  --bind ADDRESS           bind address (127.0.0.1 default)             [127.0.0.1]\n"
        "  --allow-lan              allow non-loopback bind (requires --tls)\n"
        "  --tls                    Windows Schannel TLS with the persistent host identity (default on)\n"
        "  --no-tls                 plaintext, loopback diagnostic only\n"
        "  --allow-input            allow remote keyboard/mouse when game focused\n"
        "  --game-only              game-window capture mode (default)\n"
        "  --desktop-diagnostic     explicit R1 full-desktop diagnostic mode\n"
        "  --no-cursor              do not draw the mouse pointer\n"
        "  --no-consent-prompt      skip the Allow/Deny dialog (session code still required)\n"
        "  --cli                    run in console-only mode instead of opening the control window\n"
        "  --list-displays          print displays and exit\n"
        "  --lang CODE              UI language: pt-BR or en                     [auto]\n"
        "  --log-level LEVEL        trace|debug|info|warn|error                  [info]\n"
        "  --exit-after S           (--cli) stop the host cleanly after S seconds (tests)\n\n"
        "keys while running (--cli): [d] disconnect  [x] stop game  [e] emergency-stop input  [k] keyframe  [s] stats  [q] quit\n",
        kVersionString);
}

void PrintStats(host::StreamServer& server, host::GameSessionCoordinator& coord, platform::ProcessMetrics& proc,
                diagnostics::GpuUsageSampler& gpu, bool detailed) {
    const auto s = server.Stats();
    const auto ps = proc.Sample();
    const auto g = gpu.Sample();
    const auto p = coord.PipelineStats();
    std::string line = std::format("[{}|{}]", host::ToString(s.state), net::ToString(coord.SessionState()));
    if (s.state == host::SessionState::Streaming) {
        line += std::format(" client='{}' ", s.clientName);
        if (p) {
            line += std::format("capture {:.0f} fps | encoded {:.0f} fps {:.0f} kbps | encode {:.2f} ms | ", p->captureFps,
                                p->encodedFps, p->encodedKbps, p->encodeMs.avgMs);
        }
        line += std::format("sent {:.0f} fps | queue {} | rtt {:.2f} ms | client recv {:.0f} / render {:.0f} fps",
                            s.sentFps, s.queueDepth, s.rttMs, s.client.receivedFpsX100 / 100.0, s.client.renderedFpsX100 / 100.0);
    }
    line += std::format(" | cpu {:.1f}% ws {:.0f} MiB", ps.cpuPercent, ps.workingSetBytes / 1048576.0);
    if (g.available) line += std::format(" | gpu enc {:.0f}% (system-wide)", g.videoEncode);
    std::printf("%s\n", line.c_str());
    if (detailed) {
        std::printf("  frames sent=%llu dropped(queue full)=%llu discarded(await keyframe)=%llu keyframe requests=%llu\n"
                    "  rejected input events=%llu auth failures=%u private=%.1f MiB handles=%u\n",
                    static_cast<unsigned long long>(s.framesSent), static_cast<unsigned long long>(s.framesDroppedQueueFull),
                    static_cast<unsigned long long>(s.framesDiscardedAwaitingKeyframe),
                    static_cast<unsigned long long>(s.keyframeRequests), static_cast<unsigned long long>(s.rejectedInputEvents),
                    s.authFailures, ps.privateBytes / 1048576.0, ps.handleCount);
        if (p) {
            std::printf("  pipeline: source %ux%u on '%s' via %s | acquire->bitstream avg %.2f ms max %.2f ms | "
                        "capture restarts %llu | keyframes %llu\n",
                        p->sourceWidth, p->sourceHeight, p->adapterName.c_str(), p->encoderName.c_str(),
                        p->hostLatencyMs.avgMs, p->hostLatencyMs.maxMs, static_cast<unsigned long long>(p->captureRestarts),
                        static_cast<unsigned long long>(p->keyframes));
        }
    }
    std::fflush(stdout);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    CommandLine cli;
    cli.Option("config").Option("games-file").Option("display").Option("width").Option("height").Option("fps")
        .Option("bitrate").Option("keyframe-interval").Option("encoder").Option("port").Option("bind").Option("lang").Option("log-level").Option("exit-after").Option("page")
        .Flag("allow-lan").Flag("tls").Flag("no-tls").Flag("allow-input").Flag("game-only").Flag("desktop-diagnostic")
        .Flag("no-cursor").Flag("no-consent-prompt").Flag("cli").Flag("list-displays").Flag("help");
    const auto parseSt = cli.Parse(CommandLine::FromWide(argc, argv));
    platform::SetupGuiProcessConsole(parseSt && cli.Has("cli"));
    if (!parseSt || cli.Has("help")) {
        if (!parseSt) std::fprintf(stderr, "error: %s\n\n", parseSt.error().message.c_str());
        PrintUsage();
        return parseSt ? 0 : 2;
    }

    auto appData = platform::AppDataDirectory();
    log::Level level = log::Level::Info;
    if (auto l = cli.Get("log-level"); l && !log::ParseLevel(*l, level)) {
        std::fprintf(stderr, "error: invalid --log-level\n");
        return 2;
    }
    // R5.4.4: the logger writes under one mutex. A console in QuickEdit / selection mode (or a full pipe) blocks
    // that write, which froze every logging thread, the UI included. The window mode therefore echoes to stderr
    // only when it is a disk file; --cli keeps the console echo (the console is its UI).
    const bool echoStderr = cli.Has("cli") || ::GetFileType(::GetStdHandle(STD_ERROR_HANDLE)) == FILE_TYPE_DISK;
    log::Configure(level, appData ? *appData / L"logs" / L"host.log" : std::filesystem::path{}, echoStderr);
    ORBIT_LOG_INFO("startup", "{} host pid={}", kBuildLabel, ::GetCurrentProcessId());

    if (cli.Has("list-displays")) {
        for (const auto& o : platform::EnumerateOutputs()) {
            const auto& r = o.desc.DesktopCoordinates;
            std::printf("%u: %s %ldx%ld at (%ld,%ld) on %s\n", o.globalIndex, platform::WideToUtf8(o.desc.DeviceName).c_str(),
                        r.right - r.left, r.bottom - r.top, r.left, r.top, platform::AdapterName(o.adapter.Get()).c_str());
        }
        return 0;
    }

    HostConfig config;
    if (auto file = cli.Get("config")) {
        auto kv = LoadKeyValueFile(platform::Utf8ToWide(*file));
        if (!kv) { std::fprintf(stderr, "error: %s\n", kv.error().Describe().c_str()); return 2; }
        for (const auto& [k, v] : *kv) {
            if (auto st = ApplyHostSetting(config, k, v); !st) {
                std::fprintf(stderr, "error in %s: %s\n", file->c_str(), st.error().message.c_str());
                return 2;
            }
        }
    }
    for (const auto& [k, v] : cli.Values()) {
        if (k == "config" || k == "games-file" || k == "log-level" || k == "exit-after" || k == "page") continue;
        const std::string key = k == "keyframe-interval" ? "keyframe_interval" : k;
        if (auto st = ApplyHostSetting(config, key, v); !st) {
            std::fprintf(stderr, "error: --%s: %s\n", k.c_str(), st.error().message.c_str());
            return 2;
        }
    }
    if (cli.Has("no-cursor")) config.video.captureCursor = false;
    if (cli.Has("no-consent-prompt")) config.requireConsentPrompt = false;
    if (cli.Has("allow-lan")) config.allowLan = true;
    if (cli.Has("tls")) config.useTls = true;
    if (cli.Has("no-tls")) config.useTls = false;  // plaintext loopback diagnostic only
    if (cli.Has("allow-input")) config.allowRemoteInput = true;
    if (cli.Has("desktop-diagnostic")) config.desktopDiagnostic = true;
    if (cli.Has("game-only")) config.desktopDiagnostic = false;

    std::filesystem::path gamesPath;
    if (auto gf = cli.Get("games-file")) {
        gamesPath = platform::Utf8ToWide(*gf);
    } else if (auto def = library::GameLibrary::DefaultPath()) {
        gamesPath = *def;
    }

    if (auto st = config.Validate(); !st) {
        std::fprintf(stderr, "error: %s\n", st.error().Describe().c_str());
        return 2;
    }
    if (config.language) SetCurrentLanguage(*config.language);

    platform::ComScope com;
    net::WinsockScope wsa;
    if (!wsa.Ok()) { std::fprintf(stderr, "error: Winsock initialisation failed\n"); return 1; }

    auto code = security::SessionCode::Generate();
    if (!code) { std::fprintf(stderr, "error: %s\n", code.error().Describe().c_str()); return 1; }
    const std::string codeText = code->Display();

    if (!cli.Has("cli")) {
        if (auto pg = cli.Get("page")) {
            const std::string v = *pg;
            host::SetHostStartPage(v == "library" ? 1 : v == "devices" ? 2 : v == "settings" ? 3 : 0);
        }
        std::printf("OrbitStream Host %s — control window opened.\n", kVersionString);
        // R4.2: the code is shown only inside the window (masked until "Show"); never on the console,
        // where a launcher, terminal log or screen share could capture it.
        std::fflush(stdout);
        const int rc = host::RunHostWindow(config, std::move(*code), gamesPath);
        log::Shutdown();
        return rc;
    }

    auto output = platform::FindOutput(config.displayIndex);
    if (!output) { std::fprintf(stderr, "error: %s\n", output.error().Describe().c_str()); return 1; }
    const auto& dc = output->desc.DesktopCoordinates;

    std::uint8_t encodeMask = kCodecMaskH264;  // R7.0
    {
        auto ctx = platform::CreateD3D11Device(output->adapter.Get());
        if (!ctx) { std::fprintf(stderr, "error: %s\n", ctx.error().Describe().c_str()); return 1; }
        const auto probe = encoder::ProbeNvenc(ctx->device.Get());
        encodeMask = encoder::NvencEncodeMask(probe);
        if (!probe.sessionOpened) {
            std::fprintf(stderr, "error: NVENC hardware encoding is not available on '%s': %s\n",
                         platform::AdapterName(output->adapter.Get()).c_str(), probe.error.c_str());
            return 1;
        }
    }


    auto lib = std::make_shared<library::GameLibrary>();
    if (!gamesPath.empty()) {
        if (auto st = lib->Load(gamesPath); !st) {
            std::fprintf(stderr, "error loading games file: %s\n", st.error().Describe().c_str());
            return 1;
        }
    }
    std::mutex libMutex;
    auto paired = std::make_shared<security::PairedDevices>();
    if (auto pdPath = security::PairedDevices::DefaultPath()) (void)paired->Load(*pdPath);

    std::shared_ptr<security::TlsIdentity> tlsId;
    if (config.useTls) {
        auto certPath = security::TlsIdentity::DefaultHostCertPath();
        auto idRes = certPath ? security::TlsIdentity::LoadOrCreatePersistent(*certPath) : Result<std::shared_ptr<security::TlsIdentity>>(std::unexpected(certPath.error()));
        if (!idRes) { std::fprintf(stderr, "error: TLS identity failed: %s\n", idRes.error().Describe().c_str()); return 1; }
        tlsId = *idRes;
    }

    std::unique_ptr<host::StreamServer> server;
    std::unique_ptr<host::GameSessionCoordinator> coord;

    host::StreamServerCallbacks callbacks;
    callbacks.consent = [](const std::string& name, const std::string& peer) { return host::AskLocalUserConsent(name, peer); };
    callbacks.getCatalog = [&] { return coord ? coord->BuildPublicCatalog() : net::GameCatalogMsg{}; };
    callbacks.onStreamingStarted = [&] { if (coord) coord->OnClientConnected(); };
    callbacks.onStreamingStopped = [&] { if (coord) coord->OnClientDisconnected(); };
    callbacks.onKeyframeRequested = [&] { if (coord) coord->RequestKeyframe(); };
    callbacks.onLaunchGame = [&](const std::string& id) { if (coord) coord->RequestLaunchGame(id); };
    callbacks.onStopGame = [&] { if (coord) coord->RequestStopGame(); };
    callbacks.onCloseGameAndDisconnect = [&] { if (coord) (void)coord->RequestCloseGameAndDisconnect(); };
    callbacks.onInputEvent = [&](const net::InputEventMsg& ev) { if (coord) coord->OnRemoteInput(ev); };
    callbacks.onGamepadState = [&](const net::GamepadStateV2Msg& gp) { if (coord) coord->OnRemoteGamepad(gp); };
    callbacks.onGamepadMalformed = [&] { if (coord) coord->OnGamepadMalformed(); };
    callbacks.onClientGamepadSupport = [&](bool on) { if (coord) coord->OnClientGamepadSupport(on); };
    callbacks.onClientPreferences = [&](const net::ClientPreferencesMsg& p) { if (coord) coord->SetClientPreferences(p); };
    callbacks.onClientCodecCaps = [&](const net::CodecCapsMsg& c) { if (coord) coord->SetClientCodecCaps(c); };

    server = std::make_unique<host::StreamServer>(config, std::move(*code), callbacks);
    server->SetHostMode(config.desktopDiagnostic ? host::HostMode::DesktopDiagnostic : host::HostMode::GameOnly);
    {
        auto p = security::PairedDevices::DefaultPath();
        server->SetPairedDevices(paired, p ? *p : std::filesystem::path{});
    }
    if (tlsId) server->SetTlsIdentity(tlsId);
    coord = std::make_unique<host::GameSessionCoordinator>(config, *server, lib, libMutex);
    server->SetHostEncodeMask(encodeMask);
    coord->SetHostEncodeMask(encodeMask);
    if (auto dir = platform::AppDataDirectory()) {
        auto control = std::make_shared<audio::HostAudioControl>(audio::CreateWin32EndpointMute(), *dir / L"audio_restore.txt");
        (void)control->RecoverAfterCrash();
        coord->SetHostAudioControl(std::move(control));
    }
    std::printf("NVENC codecs: %s\n", CodecMaskText(encodeMask).c_str());

    net::StreamConfigMsg sc;
    sc.codec = 1;
    sc.width = static_cast<std::uint16_t>(config.video.width);
    sc.height = static_cast<std::uint16_t>(config.video.height);
    sc.fps = static_cast<std::uint16_t>(config.video.fps);
    sc.bitrateKbps = config.video.bitrateKbps;
    sc.sourceWidth = static_cast<std::uint16_t>(dc.right - dc.left);
    sc.sourceHeight = static_cast<std::uint16_t>(dc.bottom - dc.top);
    server->SetStreamConfig(sc);

    if (auto st = server->Start(); !st) {
        std::fprintf(stderr, "error: cannot listen: %s\n", st.error().Describe().c_str());
        return 1;
    }
    ::SetConsoleCtrlHandler(ConsoleHandler, TRUE);

    std::printf("OrbitStream Host %s (%s)\n", kVersionString, config.desktopDiagnostic ? "Desktop Diagnostic" : "Game-Only");
    std::printf("  listening: %s:%u (lan=%s, tls=%s, input=%s)\n", config.bindAddress.c_str(), config.port,
                config.allowLan ? "on" : "off", config.useTls ? "on" : "off", config.allowRemoteInput ? "on" : "off");
    if (tlsId) {
        std::printf("  TLS SHA256: %s\n", tlsId->FingerprintHex().c_str());
        const std::string invite = security::FormatInvitation({net::InvitationAddress(config.bindAddress), config.port, tlsId->FingerprintHex()});
        std::printf("  INVITATION: %s\n", invite.c_str());
    }
    std::printf("  games    : %zu loaded from %s\n", lib->Size(), platform::WideToUtf8(gamesPath.wstring()).c_str());
    std::printf("\n  SESSION CODE: %s\n\n", codeText.c_str());
    std::fflush(stdout);

    platform::ProcessMetrics proc;
    diagnostics::GpuUsageSampler gpu;
    const HANDLE input = ::GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    const bool interactive = ::GetConsoleMode(input, &mode) != FALSE;
    auto nextStatus = std::chrono::steady_clock::now();
    std::optional<std::chrono::steady_clock::time_point> exitAt;
    if (auto ea = cli.Get("exit-after")) {
        auto n = ParseUInt(*ea, 1, 86'400);
        if (!n) { std::fprintf(stderr, "error: --exit-after: %s\n", n.error().message.c_str()); return 2; }
        exitAt = std::chrono::steady_clock::now() + std::chrono::seconds(*n);
    }
    while (!g_quitRequested) {
        if (exitAt && std::chrono::steady_clock::now() >= *exitAt) {
            ORBIT_LOG_INFO("host", "exiting: --exit-after deadline reached");
            break;
        }
        if (interactive && ::WaitForSingleObject(input, 200) == WAIT_OBJECT_0) {
            INPUT_RECORD rec{};
            DWORD read = 0;
            if (::ReadConsoleInputW(input, &rec, 1, &read) && read == 1 && rec.EventType == KEY_EVENT &&
                rec.Event.KeyEvent.bKeyDown) {
                switch (towlower(rec.Event.KeyEvent.uChar.UnicodeChar)) {
                    case L'q': g_quitRequested = true; break;
                    case L'd': server->DisconnectClient(); break;
                    case L'x': coord->RequestStopGameByHostUser(); break;
                    case L'e': coord->EmergencyStopInput(); break;
                    case L'k': coord->RequestKeyframe(); break;
                    case L's': PrintStats(*server, *coord, proc, gpu, true); break;
                    default: break;
                }
            }
        } else if (!interactive) {
            std::this_thread::sleep_for(200ms);
        }
        if (std::chrono::steady_clock::now() >= nextStatus) {
            PrintStats(*server, *coord, proc, gpu, false);
            nextStatus = std::chrono::steady_clock::now() + 2s;
        }
    }
    coord->Shutdown();  // first: closes an OrbitStream-launched game before the client link goes away
    server->Stop();
    ORBIT_LOG_INFO("host", "host stopped (cli)");
    log::Shutdown();
    return 0;
}
