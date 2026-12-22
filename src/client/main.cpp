// OrbitStreamClient (R4): connects to an OrbitStream host over Schannel TLS (or the plain
// loopback diagnostic), shows the authorised game library, launches games and plays them.
//
// Threads:
//   UI (window) thread  - Win32 messages, keyboard/mouse capture and forwarding, accessibility.
//   connection thread   - connect, TLS, authentication, reconnection, receiver (never draws).
//   render thread       - H.264 decoding, video presentation and the Direct2D interface.
//                         Renders on demand: input, state changes, new video frames or a
//                         scheduled animation step; a static screen costs no CPU or GPU.
#include <windows.h>
#include <mfapi.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "audio/AudioPlayback.h"
#include "audio/OpusCodec.h"
#include "client/BarcodeReader.h"
#include "client/ClientSettings.h"
#include "client/ClientShell.h"
#include "client/ReconnectPolicy.h"
#include "ui/UiTrace.h"
#include "client/ClientStats.h"
#include "core/Clock.h"
#include "core/Version.h"
#include "core/CommandLine.h"
#include "core/Config.h"
#include "core/FramePacer.h"
#include "core/Json.h"
#include "core/Locale.h"
#include "core/Log.h"
#include "decoder/MfH264Decoder.h"
#include "diagnostics/GpuUsage.h"
#include "input/ClientInputMapping.h"
#include "input/GamepadReader.h"
#include "network/Handshake.h"
#include "network/UdpResilience.h"
#include "network/KeyframeGate.h"
#include "network/AdaptiveBitrate.h"
#include "network/NetworkMetrics.h"
#include "network/Socket.h"
#include "network/UdpTransport.h"
#include "orbit/Version.h"
#include "platform/Console.h"
#include "platform/D3D11.h"
#include "platform/HardwareInfo.h"
#include "platform/ProcessMetrics.h"
#include "platform/Win32.h"
#include "platform/WindowTheme.h"
#include "renderer/D3D11Renderer.h"
#include "security/Invitation.h"
#include "security/SecretStore.h"
#include "security/Tls.h"
#include "security/TrustedHosts.h"
#include "ui/Accessibility.h"
#include "ui/Canvas.h"
#include "ui/Theme.h"
#include "ui/Ui.h"

#pragma comment(lib, "xinput.lib")

using namespace orbit;
using namespace std::chrono_literals;
using client::ClientMeters;
using client::ConnectRequest;
using client::ConnPhase;

namespace {

constexpr UINT WM_APP_VIDEO_DONE = WM_APP + 1;
constexpr UINT WM_APP_SET_CAPTURE = WM_APP + 2;  // wParam: 1 capture, 0 release
constexpr UINT WM_APP_FULLSCREEN = WM_APP + 3;
constexpr UINT WM_APP_APPLY_THEME = WM_APP + 4;  // wParam: 1 dark, 0 light
constexpr std::size_t kFrameQueueCapacity = 4;  // ~66 ms at 60 fps; twice as many frames from 90 fps (R8.1)

struct ReceivedFrame {
    net::VideoFrameHeaderMsg header;
    std::vector<std::uint8_t> bitstream;
    std::int64_t receivedUs = 0;
};

struct SystemSample {
    platform::ProcessSample process;
    diagnostics::GpuEngineUsage gpu;
};

struct Options {
    ClientConfig config;
    std::string code;
    std::string autoGameId;
    std::string clientName = "OrbitStream client";
    std::uint32_t reconnectAttempts = 5;
    std::uint32_t exitAfterSeconds = 0;  // 0 = run until closed
    bool latencyProbe = false;
    bool autoConnect = false;
    std::optional<client::Page> startPage;  // --page (documentation screenshots / tests)
};

struct RunSummary {
    std::vector<double> recvFps, renderFps, decodeMs, renderMs, transitMs, capToPresentMs, capToPresentMax, cpu, gpuDec, kbps;
    std::vector<double> patternToCapture, patternToPresent, patternToPresentMax;
    std::uint64_t probesOk = 0, probesFailed = 0;
    std::uint64_t framesRendered = 0, dropped = 0;
    std::uint64_t framesDecoded = 0, discardedAwaitKey = 0, keyframeRequests = 0, decodeErrors = 0;
    std::string error;
};

double Mean(const std::vector<double>& v) { return v.empty() ? 0.0 : std::accumulate(v.begin(), v.end(), 0.0) / v.size(); }
double Max(const std::vector<double>& v) { return v.empty() ? 0.0 : *std::max_element(v.begin(), v.end()); }

std::optional<std::filesystem::path> AppFile(const wchar_t* name) {
    auto dir = platform::AppDataDirectory();
    if (!dir) return std::nullopt;
    return *dir / name;
}

// State shared by the three threads. Fields are grouped by the mutex that guards them.
struct Shared {
    HWND hwnd = nullptr;
    std::atomic<std::uint32_t> pxW{1280}, pxH{800}, dpi{96};
    std::atomic<bool> minimized{false}, fullscreen{false}, resized{true}, displayChanged{false};
    std::atomic<std::uint32_t> streamFps{60};  // R8.1: negotiated
    HMONITOR monitor = nullptr;  // R8.1: window thread only
    std::atomic<bool> streamInputMode{false};
    std::atomic<bool> toggleOverlay{false}, toggleStats{false};
    std::atomic<bool> toggleQuick{false};  // R7.0 Quick Overlay (Ctrl+Alt+O)
    std::atomic<int> overlayShortcut{0}, fullscreenShortcut{0};
    std::atomic<bool> darkTheme{true}, inputLockedByHost{false};

    // Render-thread wake-up: UI events, received frames.
    std::mutex wakeMutex;
    std::condition_variable wakeCv;
    bool wake = false;
    std::vector<ui::InputEvent> events;
    std::deque<ReceivedFrame> frames;

    void Wake() {
        {
            std::lock_guard lock(wakeMutex);
            wake = true;
        }
        wakeCv.notify_one();
    }
    void PushEvent(const ui::InputEvent& e) {
        {
            std::lock_guard lock(wakeMutex);
            if (events.size() < 512) events.push_back(e);
            wake = true;
        }
        wakeCv.notify_one();
    }

    // Connection / session state (stateMutex).
    std::mutex stateMutex;
    ConnPhase phase = ConnPhase::Idle;
    std::string hostAddress;
    std::uint16_t port = 0;
    bool tls = true;
    std::wstring connMessage;
    bool connError = false;
    client::ConnReport report;  // R4.2
    net::DirectView p2p;        // R8.0 (stateMutex)
    std::atomic<std::size_t> directBudget{0};  // R8.0: 1164 / 1380 while a Direct-P2P session runs, else 0
    std::atomic<int> directNat{0};              // net::NatMapping
    int reconnectAttempt = 0;
    std::vector<net::GameCatalogEntryMsg> catalog;
    std::string statusDetail;
    net::SessionError statusError = net::SessionError::None;
    std::string inputReason;
    std::optional<net::InputDiagnosticsMsg> inputDiag;
    net::StreamConfigMsg streamCfg;
    std::atomic<std::uint64_t> catalogRev{0}, stateRev{0}, hostsRev{0};
    std::atomic<net::GameSessionState> gameState{net::GameSessionState::Disconnected};
    std::atomic<bool> inputEnabled{false};
    std::atomic<bool> pausedByLocalUse{false};  // R9.1: the Host user is using their mouse; ends by itself, so the capture is kept
    void Touch() {
        stateRev.fetch_add(1, std::memory_order_release);
        Wake();
    }

    // UI -> connection requests.
    std::mutex reqMutex;
    std::condition_variable_any reqCv;
    std::optional<ConnectRequest> pendingConnect;
    std::mutex stopMutex;
    std::stop_source* activeConnStop = nullptr;
    std::atomic<bool> userCancelled{false};

    std::mutex channelMutex;
    net::MessageChannel* channel = nullptr;
    std::uint64_t inputGeneration = 0; // protected by channelMutex
    std::atomic<bool> clearVideo{false}, requestKey{false};
    std::atomic<bool> requestKeyUdp{false};  // R5.4: IDR request from the UDP reassembler (no extra gate reset)
    // R5.4.1: per-session IDR request accounting. keyReqBase = ClientMeters::keyframeRequests when the session began
    // (the overlay/report show requests of THIS session); keyframesAdmitted counts IDRs that passed the gate, so the
    // render loop does not re-request (and re-break the gate) while a keyframe is already queued behind stale frames.
    std::atomic<std::uint64_t> keyReqBase{0}, keyframesAdmitted{0};

    std::mutex audioMutex;
    std::shared_ptr<audio::AudioPlayback> audio;
    std::atomic<int> volumePercent{100};
    std::atomic<bool> muted{false};

    // Input (window thread, except the counters).
    input::HeldInputTracker held;
    std::atomic<bool> mouseCaptured{false};
    bool hasLastMouse = false, trackingLeave = false;
    int lastMouseX = 0, lastMouseY = 0;
    std::atomic<std::uint64_t> inputCaptured{0}, inputSent{0}, inputSuppressed{0};

    // Client streaming limits sent to the host after authentication and when changed.
    std::mutex prefsMutex;
    net::ClientPreferencesMsg prefs;
    std::atomic<bool> prefsDirty{false};
    // R7.0 codec negotiation: this PC's HARDWARE decode mask, the setting, and what the Host answered (0 = legacy Host).
    std::atomic<std::uint8_t> decodeMask{kCodecMaskH264};
    std::atomic<std::uint8_t> codecPreference{0};
    std::atomic<std::uint8_t> hostEncodeMask{0};
    std::atomic<bool> codecCapsDirty{false};

    // R5.3 media transport (UDP-GCM with TCP-TLS fallback).
    std::atomic<bool> preferUdp{false};
    std::atomic<net::UdpTransportState> transport{net::UdpTransportState::TcpOnly};
    std::atomic<net::UdpFallbackReason> lastUdpFallback{net::UdpFallbackReason::None};
    std::atomic<std::uint64_t> udpFallbacks{0};
    std::atomic<std::uint64_t> udpRecoveries{0};  // R7.0: Host re-probes that brought media back to UDP-GCM
    std::mutex udpStatsMutex;
    net::udp::MediaCounters udpStats;

    std::atomic<bool> wantSystemSamples{false};
    std::mutex sysMutex;
    SystemSample sys;

    // R6.0 controllers: XInput -> GamepadState v2 (orbit-gamepad thread); rumble / host status from the Host.
    std::atomic<bool> gamepadEnabled{true};
    // R7.0 auto-reconnect: setting, and the game to resume on the Host after an unexpected drop (stateMutex).
    std::atomic<bool> autoReconnect{true};
    std::string lastLaunchGameId, resumeGameId;
    std::atomic<int> gamepadDeadzone{0};
    std::array<std::atomic<std::uint16_t>, 4> rumble{};  // largeMotor << 8 | smallMotor, from GamepadRumble
    std::atomic<bool> gamepadXInput{false};
    std::atomic<int> gamepadsDetected{0}, gamepadsForwarded{0};
    std::atomic<std::uint64_t> gamepadSent{0}, gamepadNeutralized{0};
    std::optional<net::GamepadHostStatusMsg> hostGamepad;  // guarded by stateMutex

    std::unique_ptr<ui::AccessibleTree> a11y;
};

void SendOnChannel(Shared& s, net::MessageType type, const std::vector<std::uint8_t>& payload) {
    std::lock_guard lock(s.channelMutex);
    if (s.channel) (void)s.channel->Send(type, payload);
}

// ---- window thread: input forwarding ------------------------------------------------------

void ForwardInput(Shared& s, net::InputEventMsg ev) {
    if (s.gameState.load() != net::GameSessionState::Playing || !s.streamInputMode.load()) return;
    ++s.inputCaptured;
    std::lock_guard lock(s.channelMutex);
    // Never send or accumulate events while input is disabled or locked/suspended by the Host.
    if (!s.inputEnabled.load() || s.inputLockedByHost.load()) {
        ++s.inputSuppressed;
        return;
    }
    ev.generation = s.inputGeneration;
    if (s.channel && s.channel->Send(net::MessageType::InputEvent, net::Encode(ev))) {
        s.held.OnSent(ev);
        ++s.inputSent;
    }
}

void ReleaseAllHeldInput(Shared& s) {
    std::lock_guard lock(s.channelMutex);
    const auto releases = s.held.ReleaseAll();
    if (!s.channel || !s.inputEnabled || s.inputLockedByHost) return;
    for (auto r : releases) {
        r.generation = s.inputGeneration;
        (void)s.channel->Send(net::MessageType::InputEvent, net::Encode(r));
    }
}

// ---- R6.0 controller forwarding (orbit-gamepad thread, one per session) ----------------------------------------
// Forwarding is allowed only while streaming with remote input enabled and unlocked by the Host, the stream view
// in input mode and the Client window in the foreground. Any of those turning false sends a neutral state first,
// so the Host never keeps a button pressed; the session end tells the Host to unplug every virtual controller.
bool GamepadForwardingAllowed(const Shared& s) {
    return s.gamepadEnabled.load() && s.gameState.load() == net::GameSessionState::Playing && s.streamInputMode.load() &&
           ((s.inputEnabled.load() && !s.inputLockedByHost.load()) || s.pausedByLocalUse.load()) &&  // R9.1: the Host decides during a pause
           s.hwnd && ::GetForegroundWindow() == s.hwnd;
}

void SendGamepadMessages(Shared& s, const std::vector<net::GamepadStateV2Msg>& msgs) {
    if (msgs.empty()) return;
    std::lock_guard lock(s.channelMutex);
    if (!s.channel) return;
    for (const auto& m : msgs) (void)s.channel->Send(net::MessageType::GamepadState, net::Encode(m));
}

void RunGamepadForwarding(Shared& s, std::stop_token st) {
    platform::SetCurrentThreadName(L"orbit-gamepad");
    input::GamepadReader reader;  // XInput from System32, loaded at run time
    s.gamepadXInput = reader.Available();
    input::GamepadForwarder fwd({std::clamp(s.gamepadDeadzone.load(), 0, 50), 500'000});
    std::array<std::uint16_t, 4> applied{};  // rumble values already sent to the physical pads
    bool wasActive = false, wasEnabled = true;
    while (!st.stop_requested()) {
        const std::int64_t now = NowUs();
        const bool enabled = s.gamepadEnabled.load() && reader.Available();
        if (!enabled) {
            if (wasEnabled) SendGamepadMessages(s, fwd.DisconnectAll());  // setting switched off mid-session
            reader.StopAllRumble();
            applied = {};
        } else {
            const input::PadArray pads = reader.Poll(now);
            const bool active = GamepadForwardingAllowed(s);
            SendGamepadMessages(s, fwd.Tick(pads, active, now));
            for (int i = 0; i < 4; ++i) {
                const std::uint16_t want = active ? s.rumble[i].load() : 0;  // motors off while not forwarding
                if (want == applied[i]) continue;
                reader.SetRumble(i, static_cast<std::uint8_t>(want >> 8), static_cast<std::uint8_t>(want & 0xFF));
                applied[i] = want;
            }
            if (wasActive && !active) ORBIT_LOG_INFO("gamepad", "controller forwarding paused (focus, overlay or input disabled): neutral state sent");
            wasActive = active;
        }
        wasEnabled = enabled;
        s.gamepadsDetected = reader.ConnectedCount();
        s.gamepadsForwarded = fwd.ForwardedCount();
        s.gamepadSent = fwd.Sent();
        s.gamepadNeutralized = fwd.Neutralizations();
        std::this_thread::sleep_for(8ms);  // ~125 Hz
    }
    SendGamepadMessages(s, fwd.DisconnectAll());
    reader.StopAllRumble();
    s.gamepadsForwarded = 0;
}

void ClipToWindow(Shared& s) {
    RECT rc{};
    ::GetClientRect(s.hwnd, &rc);
    ::MapWindowPoints(s.hwnd, nullptr, reinterpret_cast<POINT*>(&rc), 2);
    ::ClipCursor(&rc);
}

void SetMouseCaptured(Shared& s, bool capture) {
    if (capture == s.mouseCaptured.load() || !s.hwnd) return;
    s.mouseCaptured = capture;
    RAWINPUTDEVICE rid{0x01, 0x02, capture ? 0u : static_cast<DWORD>(RIDEV_REMOVE), capture ? s.hwnd : nullptr};
    ::RegisterRawInputDevices(&rid, 1, sizeof(rid));
    if (capture) {
        ClipToWindow(s);
        ::ShowCursor(FALSE);
    } else {
        ::ClipCursor(nullptr);
        ::ShowCursor(TRUE);
        ReleaseAllHeldInput(s);
    }
    s.hasLastMouse = false;
    ORBIT_LOG_INFO("input", "mouse {}", capture ? "captured (Ctrl+Alt+M releases)" : "released");
    s.Touch();
}

WINDOWPLACEMENT g_placement{sizeof(WINDOWPLACEMENT)};
LONG_PTR g_windowedStyle = 0;
LONG_PTR g_windowedExStyle = 0;

void SnapFullscreenToMonitor(Shared& s) {
    if (!s.hwnd || !s.fullscreen.load()) return;
    MONITORINFO mi{sizeof(mi)};
    ::GetMonitorInfoW(::MonitorFromWindow(s.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    const auto bounds = ComputeBorderlessFullscreenBounds(
        MonitorBounds{mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom, s.dpi.load()});
    ::SetWindowPos(s.hwnd, HWND_TOP, bounds.left, bounds.top, bounds.Width(), bounds.Height(),
                   SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
}

void ToggleFullscreen(Shared& s) {
    HWND h = s.hwnd;
    if (!h) return;
    if (!s.fullscreen) {
        g_windowedStyle = ::GetWindowLongPtrW(h, GWL_STYLE);
        g_windowedExStyle = ::GetWindowLongPtrW(h, GWL_EXSTYLE);
        ::GetWindowPlacement(h, &g_placement);
        const auto fs = platform::ComputeBorderlessFullscreenStyles({g_windowedStyle, g_windowedExStyle});
        s.fullscreen = true;
        ::SetWindowLongPtrW(h, GWL_STYLE, fs.style | WS_VISIBLE);
        ::SetWindowLongPtrW(h, GWL_EXSTYLE, fs.exStyle);
        SnapFullscreenToMonitor(s);
    } else {
        s.fullscreen = false;
        ::SetWindowLongPtrW(h, GWL_STYLE, g_windowedStyle);
        ::SetWindowLongPtrW(h, GWL_EXSTYLE, g_windowedExStyle);
        (void)platform::ApplyNativeWindowTheme(h, s.darkTheme.load());
        ::SetWindowPlacement(h, &g_placement);
        ::SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    if (s.mouseCaptured) ClipToWindow(s);
    s.Touch();
}

bool IsFullscreenShortcut(const Shared& s, UINT msg, WPARAM vk, LPARAM lp) {
    const bool ctrl = ::GetKeyState(VK_CONTROL) < 0, shift = ::GetKeyState(VK_SHIFT) < 0, alt = ::GetKeyState(VK_MENU) < 0;
    const bool altEnter = (msg == WM_SYSKEYDOWN && vk == VK_RETURN && (lp & (1 << 29)) && !ctrl && !shift);
    switch (static_cast<client::FullscreenShortcut>(s.fullscreenShortcut.load())) {
        case client::FullscreenShortcut::F11Only: return vk == VK_F11 && !ctrl && !alt && !shift;
        case client::FullscreenShortcut::CtrlAltF: return vk == 'F' && ctrl && alt && !shift;
        default: return (vk == VK_F11 && !ctrl && !alt && !shift) || altEnter;
    }
}

bool IsOverlayShortcut(const Shared& s, WPARAM vk) {
    const bool ctrl = ::GetKeyState(VK_CONTROL) < 0, shift = ::GetKeyState(VK_SHIFT) < 0, alt = ::GetKeyState(VK_MENU) < 0;
    switch (static_cast<client::OverlayShortcut>(s.overlayShortcut.load())) {
        case client::OverlayShortcut::CtrlAltO: return vk == 'O' && ctrl && alt && !shift;
        case client::OverlayShortcut::F1: return vk == VK_F1 && !ctrl && !alt;
        default: return vk == 'O' && ctrl && shift && !alt;
    }
}

float DipScale(const Shared& s) { return static_cast<float>(s.dpi.load()) / 96.0f; }

ui::InputEvent MouseEvent(const Shared& s, ui::InputEvent::Type t, LPARAM lp, int button = 0) {
    ui::InputEvent e;
    e.type = t;
    e.x = static_cast<float>(static_cast<short>(LOWORD(lp))) / DipScale(s);
    e.y = static_cast<float>(static_cast<short>(HIWORD(lp))) / DipScale(s);
    e.button = button;
    e.shift = ::GetKeyState(VK_SHIFT) < 0;  // Shift+click extends a text selection
    e.ctrl = ::GetKeyState(VK_CONTROL) < 0;
    return e;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* s = reinterpret_cast<Shared*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            break;
        }
        case WM_NCCALCSIZE:
            if (s && s->fullscreen.load()) return 0;
            break;
        case WM_NCPAINT:
            if (s && s->fullscreen.load()) return 0;
            break;
        case WM_GETOBJECT:
            if (s && s->a11y) {
                if (LRESULT r = s->a11y->HandleGetObject(wp, lp)) return r;
            }
            break;
        case WM_SIZE:
            if (s) {
                s->minimized = (wp == SIZE_MINIMIZED);
                if (wp != SIZE_MINIMIZED) {
                    s->pxW = std::max<UINT>(LOWORD(lp), 1);
                    s->pxH = std::max<UINT>(HIWORD(lp), 1);
                    s->resized = true;
                }
                if (s->mouseCaptured) ClipToWindow(*s);
                s->Wake();
            }
            return 0;
        case WM_MOVE:
            if (s && s->mouseCaptured) ClipToWindow(*s);
            if (s) {  // R8.1: dragged to another monitor (other refresh rate, possibly the same DPI)
                const HMONITOR mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                if (mon != s->monitor) {
                    s->monitor = mon;
                    s->displayChanged = true;
                    s->Wake();
                }
            }
            break;
        case WM_DPICHANGED: {
            if (s) {
                s->dpi = HIWORD(wp);
                s->displayChanged = true;
            }
            if (s && s->fullscreen.load()) {
                SnapFullscreenToMonitor(*s);
            } else {
                const auto* r = reinterpret_cast<const RECT*>(lp);
                ::SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            }
            if (s) s->Wake();
            return 0;
        }
        case WM_DISPLAYCHANGE:
            if (s) {
                if (s->fullscreen.load()) SnapFullscreenToMonitor(*s);
                s->displayChanged = true;
                s->Wake();
            }
            break;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            const UINT dpi = ::GetDpiForWindow(hwnd);
            mmi->ptMinTrackSize = {static_cast<LONG>(MulDiv(720, dpi, 96)), static_cast<LONG>(MulDiv(500, dpi, 96))};
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT:
            ::ValidateRect(hwnd, nullptr);
            if (s) s->Wake();
            return 0;
        case WM_SETCURSOR:
            if (s && s->mouseCaptured && LOWORD(lp) == HTCLIENT) {
                ::SetCursor(nullptr);
                return TRUE;
            }
            break;
        case WM_APP_SET_CAPTURE:
            if (s) {
                const bool want = wp != 0 && !s->inputLockedByHost && s->inputEnabled.load() && s->gameState.load() == net::GameSessionState::Playing;
                SetMouseCaptured(*s, want);
            }
            return 0;
        case WM_APP_FULLSCREEN:
            if (s && s->fullscreen.load() != (wp != 0)) ToggleFullscreen(*s);
            return 0;
        case WM_APP_APPLY_THEME:
            (void)platform::ApplyNativeWindowTheme(hwnd, wp != 0);
            return 0;
        case WM_APP_VIDEO_DONE: ::DestroyWindow(hwnd); return 0;
        case WM_INPUT:
            if (s && s->mouseCaptured && ((!s->inputEnabled.load() && !s->pausedByLocalUse.load()) || !s->streamInputMode.load())) SetMouseCaptured(*s, false);
            if (s && s->mouseCaptured) {
                RAWINPUT ri{};
                UINT size = sizeof(ri);
                if (::GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) !=
                        static_cast<UINT>(-1) &&
                    ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) &&
                    (ri.data.mouse.lLastX != 0 || ri.data.mouse.lLastY != 0)) {
                    ForwardInput(*s, {2, 0, ri.data.mouse.lLastX, ri.data.mouse.lLastY, 0});
                }
            }
            break;  // DefWindowProc must see WM_INPUT
        case WM_MOUSEMOVE:
            if (!s) break;
            if (!s->trackingLeave) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                s->trackingLeave = ::TrackMouseEvent(&tme) != FALSE;
            }
            if (s->streamInputMode) {
                if (!s->mouseCaptured) {
                    const int x = static_cast<short>(LOWORD(lp)), y = static_cast<short>(HIWORD(lp));
                    if (s->hasLastMouse && (x != s->lastMouseX || y != s->lastMouseY)) {
                        ForwardInput(*s, {2, 0, x - s->lastMouseX, y - s->lastMouseY, 0});
                    }
                    s->lastMouseX = x;
                    s->lastMouseY = y;
                    s->hasLastMouse = true;
                }
                return 0;
            }
            s->PushEvent(MouseEvent(*s, ui::InputEvent::Type::MouseMove, lp));
            return 0;
        case WM_MOUSELEAVE:
            if (s) {
                s->trackingLeave = false;
                s->hasLastMouse = false;
                if (!s->streamInputMode) s->PushEvent({ui::InputEvent::Type::MouseLeave});
            }
            return 0;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_RBUTTONUP:
        case WM_MBUTTONUP:
        case WM_LBUTTONDBLCLK: {
            if (!s) break;
            const bool down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_LBUTTONDBLCLK;
            const int button = (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) ? 1 : (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) ? 2 : 0;
            if (s->streamInputMode) {
                if (down && button == 0 && !s->mouseCaptured && !s->inputLockedByHost && s->inputEnabled.load()) {
                    SetMouseCaptured(*s, true);  // the capturing click is consumed
                    return 0;
                }
                ForwardInput(*s, {3, static_cast<std::uint32_t>(button == 0 ? 1 : button == 1 ? 2 : 3), 0, 0, down ? 1u : 0u});
                return 0;
            }
            if (down) ::SetCapture(hwnd);
            else ::ReleaseCapture();
            s->PushEvent(MouseEvent(*s, down ? ui::InputEvent::Type::MouseDown : ui::InputEvent::Type::MouseUp, lp, button));
            return 0;
        }
        case WM_XBUTTONDOWN:
        case WM_XBUTTONUP:
            if (s && s->streamInputMode) {
                ForwardInput(*s, {3, GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 4u : 5u, 0, 0, msg == WM_XBUTTONDOWN ? 1u : 0u});
            }
            return TRUE;
        case WM_MOUSEWHEEL:
            if (!s) break;
            if (s->streamInputMode) {
                ForwardInput(*s, {4, 0, 0, GET_WHEEL_DELTA_WPARAM(wp), 0});
            } else {
                POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
                ::ScreenToClient(hwnd, &pt);
                ui::InputEvent e = MouseEvent(*s, ui::InputEvent::Type::Wheel, MAKELPARAM(pt.x, pt.y));
                e.wheel = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
                s->PushEvent(e);
            }
            return 0;
        case WM_ACTIVATE:
            if (s && LOWORD(wp) == WA_INACTIVE) {
                SetMouseCaptured(*s, false);
                ReleaseAllHeldInput(*s);
                s->hasLastMouse = false;
            }
            break;
        case WM_KILLFOCUS:
            if (s) {
                SetMouseCaptured(*s, false);
                ReleaseAllHeldInput(*s);
                s->hasLastMouse = false;
            }
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYUP: {
            if (!s) break;
            const bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
            if (down) {
                // Client shortcuts are handled here and never forwarded to the game.
                // R7.0: Ctrl+Alt+O (Quick Overlay) first: always local, even when the game menu uses the same chord.
                if (client::IsQuickOverlayChord(static_cast<std::uint32_t>(wp), ::GetKeyState(VK_CONTROL) < 0, ::GetKeyState(VK_MENU) < 0,
                                                ::GetKeyState(VK_SHIFT) < 0)) {
                    if (!(lp & (1LL << 30))) {  // not auto-repeat
                        SetMouseCaptured(*s, false);
                        ReleaseAllHeldInput(*s);  // Ctrl/Alt already went down on the Host: release them now
                        s->toggleQuick = true;
                        s->Wake();
                    }
                    return 0;
                }
                if (IsOverlayShortcut(*s, wp)) {
                    SetMouseCaptured(*s, false);
                    ReleaseAllHeldInput(*s);
                    s->toggleOverlay = true;
                    s->Wake();
                    return 0;
                }
                if (IsFullscreenShortcut(*s, msg, wp, lp)) {
                    if (!(lp & (1LL << 30))) ToggleFullscreen(*s);
                    return 0;
                }
                if (wp == VK_F2) {
                    s->toggleStats = true;
                    s->Wake();
                    return 0;
                }
                if (wp == 'M' && ::GetKeyState(VK_CONTROL) < 0 && ::GetKeyState(VK_MENU) < 0) {
                    SetMouseCaptured(*s, false);  // Ctrl+Alt+M: release the mouse
                    return 0;
                }
            }
            if (s->streamInputMode) {
                if (auto ev = input::MakeKeyEvent(down, static_cast<std::uint32_t>(wp), static_cast<std::uint32_t>(lp))) {
                    ForwardInput(*s, *ev);
                }
                return 0;
            }
            if (down) {
                ui::InputEvent e;
                e.type = ui::InputEvent::Type::KeyDown;
                e.vk = static_cast<std::uint32_t>(wp);
                e.ctrl = ::GetKeyState(VK_CONTROL) < 0;
                e.shift = ::GetKeyState(VK_SHIFT) < 0;
                e.alt = ::GetKeyState(VK_MENU) < 0;
                s->PushEvent(e);
                if (msg == WM_SYSKEYDOWN && wp != VK_F4) return 0;  // keep Alt+F4 (close) working
            }
            break;
        }
        case WM_SYSCHAR:
            return 0;  // no menu-beep for Alt shortcuts
        case WM_CHAR:
            if (s && !s->streamInputMode && wp >= 0x20 && wp != 0x7F) {
                ui::InputEvent e;
                e.type = ui::InputEvent::Type::Char;
                e.ch = static_cast<wchar_t>(wp);
                s->PushEvent(e);
            }
            return 0;
        case WM_CLOSE: ::DestroyWindow(hwnd); return 0;
        case WM_DESTROY:
            if (s) SetMouseCaptured(*s, false);
            ::PostQuitMessage(0);
            return 0;
        default: break;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

// ---- connection thread ------------------------------------------------------------------

struct ConnectAuth {
    std::optional<security::SessionCode> code;
    std::optional<net::ClientCredential> credential;
    bool trustedHostKnown = false;
    bool authenticated = false;
    std::optional<net::DeviceGrantMsg> grant;
    bool credentialRejected = false;
    std::string mismatchFingerprint;
    ~ConnectAuth() {
        if (credential) security::SecureZero(credential->secret.data(), credential->secret.size());
        if (grant) security::SecureZero(grant->secret.data(), grant->secret.size());
    }
};

std::string NormalizeFingerprint(std::string_view text) {
    std::string out;
    for (char c : text) {
        if (c == ':' || c == ' ' || c == '-') continue;
        out.push_back(c >= 'a' && c <= 'f' ? static_cast<char>(c - 32) : c);
    }
    return out;
}

bool IsLoopbackHost(std::string_view h) { return h == "127.0.0.1" || h == "::1" || h == "localhost"; }

std::optional<std::string> LocalHostFingerprint() {
    auto path = security::TlsIdentity::DefaultHostCertPath();
    if (!path) return std::nullopt;
    std::ifstream in(*path, std::ios::binary);
    if (!in) return std::nullopt;
    std::vector<std::uint8_t> der((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (der.empty() || der.size() > 64 * 1024) return std::nullopt;
    auto digest = security::Sha256(der);
    if (!digest) return std::nullopt;
    return security::FormatFingerprintHex(*digest);
}

std::wstring Wd(std::string_view s) { return platform::Utf8ToWide(s); }

// Artwork + titles of the last catalog of each host, so Home can show "continue playing"
// while disconnected. Only public catalog data (title, cover) is cached.
std::optional<std::filesystem::path> CacheDir(std::string_view address, std::uint16_t port) {
    auto dir = platform::AppDataDirectory();
    if (!dir) return std::nullopt;
    std::wstring key = Wd(address) + L"_" + std::to_wstring(port);
    for (auto& ch : key) {
        if (!(iswalnum(ch) || ch == L'.' || ch == L'_' || ch == L'-')) ch = L'_';
    }
    return *dir / L"cache" / key;
}

void CacheCatalog(std::string_view address, std::uint16_t port, const std::vector<net::GameCatalogEntryMsg>& games) {
    auto dir = CacheDir(address, port);
    if (!dir) return;
    std::error_code ec;
    std::filesystem::create_directories(*dir, ec);
    std::string list;
    for (const auto& g : games) {
        list += g.id + "|" + g.title + "\n";
        if (g.artworkPng.empty()) continue;
        const auto file = *dir / (Wd(g.id) + L".img");
        if (std::filesystem::exists(file, ec) && std::filesystem::file_size(file, ec) == g.artworkPng.size()) continue;
        (void)client::WriteFileAtomically(file, std::string_view(reinterpret_cast<const char*>(g.artworkPng.data()), g.artworkPng.size()));
    }
    (void)client::WriteFileAtomically(*dir / L"catalog.txt", list);
}

class Connection {
public:
    Connection(const Options& opt, Shared& s, ClientMeters& meters) : opt_(opt), s_(s), m_(meters) {}

    void Run(std::stop_token appStop, RunSummary& summary) {
        platform::SetCurrentThreadName(L"orbit-connection");
        platform::ComScope com;
        bool autoConnect = !opt_.code.empty() || opt_.autoConnect;
        ConnectRequest nextReq{opt_.config.hostAddress, std::to_string(opt_.config.port), opt_.code,
                               opt_.config.expectedCertFingerprint, {}};

        while (!appStop.stop_requested()) {
            if (!autoConnect) {
                std::unique_lock lock(s_.reqMutex);
                s_.reqCv.wait(lock, appStop, [this] { return s_.pendingConnect.has_value(); });
                if (appStop.stop_requested()) break;
                nextReq = std::move(*s_.pendingConnect);
                s_.pendingConnect.reset();
            }
            autoConnect = false;
            RunOne(appStop, nextReq, summary);
            security::SecureZero(nextReq.code.data(), nextReq.code.size());
            nextReq.code.clear();
            if (opt_.exitAfterSeconds) break;
        }
    }

private:
    enum class SessionEnd { Fatal, Retry, Streamed, Tested };
    static constexpr std::uint32_t kTcpConnectTimeoutMs = 8000;

    // Updates the per-step report shown on Home and Diagnostics.
    template <class F>
    void Report(F&& f) {
        {
            std::lock_guard lock(s_.stateMutex);
            f(s_.report);
        }
        s_.Touch();
    }
    // Records a classified failure (kept as the reason shown to the user, even after retries) and
    // decides whether another attempt can help.
    template <class F>
    SessionEnd Failed(client::ConnError err, F&& mark) {
        lastErr_ = err;
        Report([&](client::ConnReport& r) {
            mark(r);
            r.error = err;
        });
        return client::IsTransient(err, everStreamed_) ? SessionEnd::Retry : SessionEnd::Fatal;
    }

    void SetIdle(std::wstring message, bool error) {
        {
            std::lock_guard lock(s_.stateMutex);
            s_.phase = ConnPhase::Idle;
            s_.connMessage = std::move(message);
            s_.connError = error;
            s_.reconnectAttempt = 0;
        }
        s_.Touch();
    }
    void SetPhase(ConnPhase p, int attempt = 0) {
        {
            std::lock_guard lock(s_.stateMutex);
            s_.phase = p;
            s_.reconnectAttempt = attempt;
            if (p == ConnPhase::Connecting) s_.connMessage.clear();
        }
        s_.Touch();
    }

    bool ConfirmIdentityChange(const ClientConfig& cfg, const std::string& oldFp, const std::string& newFp) {
        ORBIT_LOG_WARN("client", "HOST IDENTITY CHANGED for {}:{}: trusted {}... now {}...", cfg.hostAddress, cfg.port,
                       oldFp.substr(0, 16), newFp.substr(0, 16));
        if (opt_.exitAfterSeconds) return false;  // scripted runs never accept a new identity
        const std::wstring text = std::format(
            L"{} {}:{}\n\n{}\n{}\n\n{}\n{}\n\n{}",
            client::L(L"WARNING: the identity of this computer changed:", L"ATENÇÃO: a identidade deste computador mudou:"),
            Wd(cfg.hostAddress), cfg.port, client::L(L"Trusted fingerprint:", L"Impressão digital confiável:"), Wd(oldFp),
            client::L(L"Presented now:", L"Apresentada agora:"), Wd(newFp),
            client::L(L"This is expected ONLY if OrbitStream was reinstalled or its identity was reset on the host. Otherwise "
                      L"someone may be impersonating it. Compare with the fingerprint shown on the host.\n\nTrust the new identity?",
                      L"Isso é esperado SOMENTE se o OrbitStream foi reinstalado ou a identidade foi redefinida no host. Caso "
                      L"contrário, alguém pode estar se passando por ele. Compare com a impressão digital exibida no host.\n\n"
                      L"Confiar na nova identidade?"));
        return ::MessageBoxW(s_.hwnd, text.c_str(), client::L(L"OrbitStream - host identity changed", L"OrbitStream - identidade do host mudou"),
                             MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
    }

    std::wstring Friendly(std::string_view raw) {
        // Plain-language connection errors (the technical text stays in the log).
        std::wstring w = Wd(raw);
        return w;
    }

    void RunOne(std::stop_token appStop, ConnectRequest nextReq, RunSummary& summary) {
        ClientConfig activeCfg = opt_.config;
        if (auto inv = security::ParseInvitation(nextReq.host)) {
            nextReq.host = inv->address;
            nextReq.port = std::to_string(inv->port);
            nextReq.fingerprint = inv->fingerprintHex;
        }
        const bool testOnly = nextReq.testOnly;
        lastErr_ = {};
        Report([&](client::ConnReport& r) {
            r = {};
            r.address = nextReq.host;
            r.port = static_cast<std::uint16_t>(std::atoi(nextReq.port.c_str()));
            r.test = testOnly;
            r.whenUnix = security::UnixNow();
        });
        auto fail = [&](std::wstring msg, std::string log, client::ConnFailure kind = client::ConnFailure::InvalidAddress) {
            if (opt_.exitAfterSeconds) summary.error = log;
            lastErr_ = {client::ConnStage::Input, kind, 0, std::move(log)};
            Report([&](client::ConnReport& r) { r.error = lastErr_; });
            SetIdle(std::move(msg), true);
        };
        net::DirectController p2pController;
        directLink_.reset();
        struct DirectReset {
            std::shared_ptr<net::DirectLink>& l;
            std::atomic<std::size_t>& b;
            ~DirectReset() {
                l.reset();
                b = 0;
            }
        } directReset{directLink_, s_.directBudget};
        // Opens a Direct-P2P path into directLink_ (first connection and, in Mode B, every automatic reconnection).
        // Returns the reason when it could not. The status view (answer code, countdown) is mirrored for the UI.
        std::shared_ptr<net::DirectLink> freshLink;
        std::mutex freshMu;
        auto establishDirect = [&](const std::function<bool()>& cancelled) -> std::optional<std::string> {
            directLink_.reset();
            s_.directBudget = 0;
            {
                std::lock_guard lock(freshMu);
                freshLink.reset();
            }
            net::DirectClientOptions waits;
            waits.skipOffer = lastDirectOffer_;
            p2pController.BeginClient(nextReq.p2pOffer, nextReq.p2pUrl, [&](std::shared_ptr<net::DirectLink> l) {
                std::lock_guard lock(freshMu);
                freshLink = std::move(l);
            }, {}, std::move(waits));
            net::DirectView v;
            for (;;) {
                v = p2pController.View();
                const bool stop = cancelled();
                if (stop) {
                    p2pController.Cancel();
                    v = {};
                }
                {
                    std::lock_guard lock(s_.stateMutex);
                    s_.p2p = v;
                }
                s_.Touch();
                if (stop) return "cancelled";
                if (v.state == net::DirectState::Connected || v.state == net::DirectState::Failed || v.state == net::DirectState::Cancelled) break;
                std::this_thread::sleep_for(100ms);
            }
            if (!nextReq.p2pUrl.empty()) lastDirectOffer_ = p2pController.LastOffer();
            if (v.state != net::DirectState::Connected) return v.error.empty() ? std::string("direct P2P failed") : v.error;
            {
                std::lock_guard lock(freshMu);
                directLink_ = std::move(freshLink);
            }
            s_.directBudget = directLink_->PayloadBudget();
            s_.directNat = static_cast<int>(directLink_->Nat().mapping);
            ORBIT_LOG_INFO("client", "direct P2P path established (budget {} B)", directLink_->PayloadBudget());
            return std::nullopt;
        };
        if (nextReq.direct) {
            if (nextReq.testOnly) return fail(client::L(L"Test connection is not available in Direct P2P mode.", L"Testar conexão não está disponível no modo Direto P2P."), "p2p test");
            SetPhase(ConnPhase::Connecting);
            if (auto err = establishDirect([&] { return appStop.stop_requested() || s_.userCancelled.load(); })) {
                if (appStop.stop_requested() || s_.userCancelled.load()) return SetIdle(client::L(L"Cancelled.", L"Cancelado."), false);
                return fail(client::L(L"Direct P2P failed: ", L"Falha no P2P direto: ") + Wd(*err), *err, client::ConnFailure::Unreachable);
            }
            auto offerFp = security::FormatFingerprintHex(directLink_->PeerFingerprint());
            if (!nextReq.fingerprint.empty() && nextReq.fingerprint != offerFp) {
                return fail(client::L(L"That room now belongs to another computer. Nothing was sent.", L"Essa sala agora pertence a outro computador. Nada foi enviado."),
                            "rendezvous room identity mismatch", client::ConnFailure::Unreachable);
            }
            nextReq.fingerprint = offerFp;
            nextReq.host = "p2p-" + offerFp.substr(0, 16);
            nextReq.port = "47900";
            Report([&](client::ConnReport& r) { r.address = nextReq.host; r.port = 47900; });
        }
        if (!nextReq.direct) if (auto st = ApplyClientSetting(activeCfg, "host", nextReq.host); !st) {
            return fail(std::format(L"{} {}", client::L(L"Invalid address:", L"Endereço inválido:"), Wd(st.error().message)), st.error().message);
        }
        if (!nextReq.direct) if (auto st = ApplyClientSetting(activeCfg, "port", nextReq.port); !st) {
            return fail(std::format(L"{} {}", client::L(L"Invalid port:", L"Porta inválida:"), Wd(st.error().message)), st.error().message);
        }
        if (nextReq.direct) {
            activeCfg.hostAddress = nextReq.host;
            activeCfg.port = 47900;
        }
        if (!nextReq.fingerprint.empty()) {
            activeCfg.expectedCertFingerprint = nextReq.fingerprint;
            activeCfg.useTls = true;
        }
        {
            std::lock_guard lock(s_.stateMutex);
            s_.hostAddress = activeCfg.hostAddress;
            s_.port = activeCfg.port;
            s_.tls = activeCfg.useTls;
        }
        security::TrustedHosts trusted;
        const auto trustedPath = security::TrustedHosts::DefaultPath();
        if (trustedPath) (void)trusted.Load(*trustedPath);
        auto saved = trusted.Find(activeCfg.hostAddress, activeCfg.port);
        std::string pin = NormalizeFingerprint(activeCfg.expectedCertFingerprint);
        if (activeCfg.useTls) {
            if (!testOnly && !pin.empty() && saved && saved->fingerprintHex != pin) {
                if (!ConfirmIdentityChange(activeCfg, saved->fingerprintHex, pin)) {
                    return fail(client::L(L"Connection cancelled: the computer's identity did not match the trusted one.",
                                          L"Conexão cancelada: a identidade do computador não confere com a confiável."),
                                "host identity changed (not confirmed)");
                }
                saved->fingerprintHex = pin;
                saved->deviceIdHex.clear();
                saved->secretBlobB64.clear();
                trusted.Upsert(*saved);
                if (trustedPath) (void)trusted.Save(*trustedPath);
            }
            if (pin.empty() && saved) pin = saved->fingerprintHex;  // a test with an invitation uses the invitation's pin
            if (pin.empty() && IsLoopbackHost(activeCfg.hostAddress)) {
                if (auto local = LocalHostFingerprint()) {
                    pin = *local;
                    ORBIT_LOG_INFO("client", "pinned the local host identity from host_identity.cer ({}...)", pin.substr(0, 16));
                }
            }
            if (pin.empty() && !testOnly) {
                return fail(client::L(L"This computer is not trusted yet. Paste the invitation (orbit://…) copied from the host.",
                                      L"Este computador ainda não é confiável. Cole o convite (orbit://…) copiado do host."),
                            "host fingerprint unknown: paste the pairing invitation", client::ConnFailure::HostUnknown);
            }
            activeCfg.expectedCertFingerprint = pin;
        }
        if (auto st = activeCfg.Validate(); !st) {
            return fail(Wd(st.error().message), st.error().Describe());
        }
        ConnectAuth auth;
        auth.trustedHostKnown = saved && saved->fingerprintHex == pin;
        if (activeCfg.useTls && saved && saved->fingerprintHex == pin) {
            if (auto c = security::TrustedHosts::Credential(*saved, security::UnixNow())) {
                auth.credential = net::ClientCredential{c->deviceId, c->secret};
                security::SecureZero(c->secret.data(), c->secret.size());
            }
        }
        if (!nextReq.code.empty() && !testOnly) {
            auto parsed = security::SessionCode::Parse(nextReq.code);
            if (!parsed) {
                return fail(std::format(L"{} {}", client::L(L"Invalid pairing code:", L"Código de pareamento inválido:"),
                                        Wd(parsed.error().message)),
                            parsed.error().message, client::ConnFailure::InvalidCode);
            }
            auth.code = std::move(*parsed);
        }
        if (!auth.code && !auth.credential && !testOnly) {
            return fail(client::L(L"Enter the pairing code shown by the host (needed only the first time).",
                                  L"Digite o código de pareamento exibido no host (necessário só na primeira vez)."),
                        "pairing code required", client::ConnFailure::InvalidCode);
        }

        if (!nextReq.direct) s_.userCancelled = false;  // a cancel during the P2P setup still counts
        everStreamed_ = false;
        lastError_.clear();
        exitDeadlineReached_ = false;
        s_.gameState = net::GameSessionState::Authenticating;
        SetPhase(ConnPhase::Connecting);

        std::stop_source connStop;
        std::stop_callback linkAppStop(appStop, [&connStop] { connStop.request_stop(); });
        {
            std::lock_guard lock(s_.stopMutex);
            s_.activeConnStop = &connStop;
        }
        if (nextReq.direct && s_.userCancelled.load()) connStop.request_stop();
        std::string runError;
        bool testPassed = false;
        const auto stoken = connStop.get_token();
        bool autoReconnecting = false;  // R7.0: retrying after an unexpected drop of a streamed session
        bool hostEnded = false;
        bool modeADropped = false;
        resumeOnConnect_ = false;
        for (std::uint32_t attempt = 0; !stoken.stop_requested(); ++attempt) {
            const std::uint32_t maxAttempts =
                autoReconnecting ? std::min<std::uint32_t>(opt_.reconnectAttempts, client::kAutoReconnectMaxAttempts) : opt_.reconnectAttempts;
            if (attempt > maxAttempts) {
                // Keep the real reason (R4.1 replaced it with a generic "giving up" message).
                runError = lastError_.empty() ? std::string("connection failed") : lastError_;
                break;
            }
            if (attempt > 0 && nextReq.direct && (!autoReconnecting || !client::CanReconnectUnattended(true, !nextReq.p2pUrl.empty()))) {
                // A punched path is single-use and in Mode A only a person can carry new codes: no retry loop.
                if (autoReconnecting) modeADropped = true;
                runError = lastError_.empty() ? std::string("direct P2P connection ended") : lastError_;
                break;
            }
            if (attempt > 0) {
                // R7.0: 1, 2, 4, 6, 8 s after a dropped session; 2 s between first-connection retries (unchanged).
                const std::int64_t waitMs = autoReconnecting ? client::AutoReconnectDelayMs(static_cast<int>(attempt)) : 2000;
                ORBIT_LOG_WARN("client", "reconnecting (attempt {}/{}, in {} ms) after: {}", attempt, maxAttempts, waitMs, lastError_);
                SetPhase(ConnPhase::Reconnecting, static_cast<int>(attempt));
                for (std::int64_t i = 0; i < waitMs / 100 && !stoken.stop_requested(); ++i) std::this_thread::sleep_for(100ms);
                if (stoken.stop_requested()) break;
                if (nextReq.direct) {  // R8.1 Mode B: new STUN probe, new codes through the room, new punch
                    if (auto err = establishDirect([&] { return stoken.stop_requested(); })) {
                        if (stoken.stop_requested()) break;
                        lastError_ = *err;
                        lastErr_ = {client::ConnStage::Tcp, client::ConnFailure::Unreachable, 0, *err};
                        continue;
                    }
                    if (security::FormatFingerprintHex(directLink_->PeerFingerprint()) != pin) {
                        runError = lastError_ = "the rendezvous room now belongs to another host identity";
                        lastErr_ = {client::ConnStage::Tls, client::ConnFailure::Unreachable, 0, lastError_};
                        break;
                    }
                }
            }
            auto result = StreamOnce(stoken, activeCfg, auth, summary, testOnly);
            if (result == SessionEnd::Tested) {
                testPassed = true;
                break;
            }
            if (auth.authenticated && activeCfg.useTls) {
                security::TrustedHost h = saved.value_or(security::TrustedHost{});
                h.address = activeCfg.hostAddress;
                h.port = activeCfg.port;
                h.fingerprintHex = pin;
                if (!nextReq.friendlyName.empty()) h.name = nextReq.friendlyName.substr(0, 40);
                h.directP2p = nextReq.direct;
                if (nextReq.direct && !nextReq.p2pUrl.empty()) {  // R8.1 Mode B: one click from now on
                    h.rendezvousUrl = nextReq.p2pUrl;
                    h.rendezvousRoom = nextReq.p2pOffer;
                }
                if (auth.grant) {
                    if (auto st = security::TrustedHosts::AttachCredential(h, auth.grant->deviceId, auth.grant->secret,
                                                                           auth.grant->expiresUnix);
                        st) {
                        auth.credential = net::ClientCredential{auth.grant->deviceId, auth.grant->secret};
                        auth.code.reset();
                        ORBIT_LOG_INFO("client", "this device is now paired with {}:{} (no pairing code needed next time)",
                                       h.address, h.port);
                    } else {
                        ORBIT_LOG_WARN("client", "could not store the device credential: {}", st.error().Describe());
                    }
                    security::SecureZero(auth.grant->secret.data(), auth.grant->secret.size());
                    auth.grant.reset();
                }
                trusted.Upsert(h);
                saved = h;
                if (trustedPath) (void)trusted.Save(*trustedPath);
                auth.authenticated = false;
                s_.hostsRev.fetch_add(1);
            }
            if (auth.credentialRejected) {
                trusted.ForgetCredential(activeCfg.hostAddress, activeCfg.port);
                if (trustedPath) (void)trusted.Save(*trustedPath);
                s_.hostsRev.fetch_add(1);
                if (auth.code) {
                    ORBIT_LOG_INFO("client", "device credential rejected; pairing again with the entered code");
                    auth.credentialRejected = false;
                    lastError_.clear();
                    --attempt;
                    continue;
                }
            }
            if (result == SessionEnd::Fatal) {
                runError = lastError_;
                break;
            }
            if (result == SessionEnd::Streamed) {
                // R7.0: only an unexpected network drop reconnects (and resumes the game); the user's Disconnect /
                // "Close game & disconnect", the Host closing or stopping, auth and protocol errors end it here.
                if (!client::ShouldAutoReconnect(lastEndCause_, s_.autoReconnect.load(), s_.userCancelled.load())) {
                    ORBIT_LOG_INFO("client", "no automatic reconnection (cause {}, setting {})", client::ToString(lastEndCause_),
                                   s_.autoReconnect.load() ? "on" : "off");
                    hostEnded = lastEndCause_ == client::SessionEndCause::HostClosed || lastEndCause_ == client::SessionEndCause::HostStopped;
                    break;
                }
                autoReconnecting = true;
                resumeOnConnect_ = true;
                attempt = 0;
            }
            if (opt_.exitAfterSeconds && exitDeadlineReached_) break;
        }
        if (!lastError_.empty() && runError.empty() && !exitDeadlineReached_) runError = lastError_;
        std::wstring idleMessage;
        if (hostEnded && !s_.userCancelled.load()) {  // R7.0: the Host ended it on purpose: not a connection failure
            runError.clear();
            lastErr_ = {};
            idleMessage = client::L(L"The host ended the session.", L"O host encerrou a sessão.");
        }
        if (modeADropped && !s_.userCancelled.load()) {
            idleMessage = client::L(L"The direct connection dropped. Generate a new P2P code on the host and connect again.",
                                    L"A conexão direta caiu. Gere um código P2P novo no Host e conecte de novo.");
        }
        resumeOnConnect_ = false;
        if (!auth.mismatchFingerprint.empty()) {
            if (ConfirmIdentityChange(activeCfg, pin, auth.mismatchFingerprint)) {
                security::TrustedHost h = saved.value_or(security::TrustedHost{});
                h.address = activeCfg.hostAddress;
                h.port = activeCfg.port;
                h.fingerprintHex = auth.mismatchFingerprint;
                h.deviceIdHex.clear();
                h.secretBlobB64.clear();
                trusted.Upsert(h);
                if (trustedPath) (void)trusted.Save(*trustedPath);
                s_.hostsRev.fetch_add(1);
                idleMessage = client::L(L"New identity trusted. Enter a new pairing code from the host and connect.",
                                        L"Nova identidade confiada. Digite um novo código de pareamento do host e conecte.");
            }
        }
        {
            std::lock_guard lock(s_.stopMutex);
            s_.activeConnStop = nullptr;
        }
        s_.gameState = net::GameSessionState::Disconnected;
        s_.inputEnabled = false;
        {
            std::lock_guard lock(s_.stateMutex);
            s_.catalog.clear();
            s_.inputDiag.reset();
        }
        s_.catalogRev.fetch_add(1);
        if (!runError.empty() && !s_.userCancelled && !exitDeadlineReached_) {
            ORBIT_LOG_ERROR("client", "session terminated: {}", runError);
        }
        if (opt_.exitAfterSeconds) summary.error = exitDeadlineReached_ ? std::string{} : runError;
        if (s_.userCancelled) {
            SetIdle(client::L(L"Disconnected.", L"Desconectado."), false);
        } else if (testPassed) {
            bool idOk = false;
            {
                std::lock_guard lock(s_.stateMutex);
                idOk = s_.report.identity == client::CheckState::Ok;
            }
            SetIdle(!activeCfg.useTls ? client::L(L"Loopback TCP test passed (plaintext).", L"Teste TCP de loopback aprovado (sem criptografia).")
                         : idOk ? client::L(L"Connection test passed: the host answered, TLS works and its identity matches the invitation. You can connect.",
                                     L"Teste de conexão aprovado: o host respondeu, o TLS funciona e a identidade confere com o convite. Você pode conectar.")
                         : client::L(L"The host answered and TLS works, but there is no invitation to verify its identity. Paste the invitation.",
                                     L"O host respondeu e o TLS funciona, mas não há convite para verificar a identidade. Cole o convite."),
                    false);
        } else if (!idleMessage.empty()) {
            SetIdle(idleMessage, false);
        } else if (!lastErr_.Empty()) {
            SetIdle(std::format(L"{}. {}", client::FailureTitle(lastErr_.kind), client::FailureAdvice(lastErr_.kind)), true);
        } else if (!runError.empty()) {
            SetIdle(std::format(L"{} {}", client::L(L"Connection failed:", L"Falha na conexão:"), Friendly(runError)), true);
        } else {
            SetIdle(client::L(L"Session ended.", L"Sessão encerrada."), false);
        }
    }

    SessionEnd StreamOnce(std::stop_token stop, const ClientConfig& cfg, ConnectAuth& auth, RunSummary& summary, bool testOnly = false) {
        const bool allowLan = !IsLoopbackHost(cfg.hostAddress);
        ORBIT_LOG_INFO("client", "connecting to {}:{} (tls={})...", cfg.hostAddress, cfg.port, cfg.useTls ? "on" : "off");
        Report([&](client::ConnReport& r) {
            ++r.attempts;
            r.tcp = client::CheckState::Running;
            r.tls = r.identity = r.pairing = client::CheckState::NotRun;
            r.tlsVersion.clear();
            r.fingerprintShort.clear();
            r.trustedHostKnown = r.usedDeviceCredential = false;
        });
        // 8 s: over a VPN the first SYN can be lost; Windows retransmits it after ~3 s and ~6 s.
        std::unique_ptr<net::ByteStream> directStream;
        if (directLink_) {  // R8.0: the punched, reliable UDP stream replaces TCP (TLS + pairing run on top, unchanged)
            directStream = directLink_->OpenControlStream();
            if (!directStream) {
                return Failed({client::ConnStage::Tcp, client::ConnFailure::Unreachable, 0, "direct link closed"},
                              [](client::ConnReport& r) { r.tcp = client::CheckState::Failed; });
            }
        }
        auto sock = directStream ? Result<net::TcpSocket>(net::TcpSocket{}) : net::TcpSocket::Connect(cfg.hostAddress, cfg.port, kTcpConnectTimeoutMs, allowLan);
        if (!sock) {
            lastError_ = sock.error().Describe();
            ORBIT_LOG_WARN("client", "TCP connect to {}:{} failed: {}", cfg.hostAddress, cfg.port, lastError_);
            return Failed(client::ClassifyTcpError(sock.error()), [](client::ConnReport& r) { r.tcp = client::CheckState::Failed; });
        }
        Report([](client::ConnReport& r) {
            r.tcp = client::CheckState::Ok;
            r.tls = client::CheckState::Running;
        });
        std::unique_ptr<net::MessageChannel> channelPtr;
        if (cfg.useTls) {
            std::optional<std::array<std::uint8_t, 32>> expectedFp;
            if (!cfg.expectedCertFingerprint.empty()) {
                auto parsedFp = security::ParseFingerprintHex(cfg.expectedCertFingerprint);
                if (!parsedFp) {
                    lastError_ = parsedFp.error().Describe();
                    return Failed({client::ConnStage::Input, client::ConnFailure::InvalidAddress, 0, "invalid TLS fingerprint"},
                                  [](client::ConnReport& r) { r.tls = client::CheckState::NotRun; });
                }
                expectedFp = *parsedFp;
            }
            std::unique_ptr<net::ByteStream> raw = directStream ? std::move(directStream) : std::make_unique<net::TcpSocket>(std::move(*sock));
            auto tls = security::TlsChannel::Connect(std::move(raw), std::nullopt, directLink_ ? 8000 : 5000, stop);
            if (!tls) {
                lastError_ = "TLS handshake failed (is the host running with TLS, on this port?): " + tls.error().Describe();
                ORBIT_LOG_WARN("client", "TLS handshake with {}:{} failed: {}", cfg.hostAddress, cfg.port, tls.error().Describe());
                return Failed(client::ClassifyTlsError(tls.error()), [](client::ConnReport& r) { r.tls = client::CheckState::Failed; });
            }
            const auto got = security::FormatFingerprintHex((*tls)->PeerFingerprint());
            const auto tlsVer = (*tls)->ProtocolVersionName();
            Report([&](client::ConnReport& r) {
                r.tls = client::CheckState::Ok;
                r.tlsVersion = tlsVer;
                r.trustedHostKnown = auth.trustedHostKnown;
                r.fingerprintShort = got.substr(0, 4) + "…" + got.substr(got.size() - 4);
            });
            if (!expectedFp && testOnly) {
                // Connection test without an invitation: TCP and TLS work, but nothing to compare the identity with.
                (*tls)->Shutdown();
                Report([](client::ConnReport& r) { r.identity = client::CheckState::Skipped; });
                return SessionEnd::Tested;
            }
            if (!expectedFp || !security::ConstantTimeEqual(*expectedFp, (*tls)->PeerFingerprint())) {
                (*tls)->Shutdown();
                if (!testOnly) auth.mismatchFingerprint = got;  // a test never offers to trust a new identity
                lastError_ = std::format("HOST IDENTITY CHANGED: {}:{} presented fingerprint {} instead of the trusted one",
                                         cfg.hostAddress, cfg.port, got);
                return Failed({client::ConnStage::Identity, client::ConnFailure::IdentityMismatch, 0,
                               "certificate fingerprint differs from the pinned one"},
                              [](client::ConnReport& r) { r.identity = client::CheckState::Failed; });
            }
            Report([](client::ConnReport& r) { r.identity = client::CheckState::Ok; });
            if (testOnly) {
                (*tls)->Shutdown();  // closes before Hello: the host counts no authentication attempt
                return SessionEnd::Tested;
            }
            channelPtr = std::make_unique<net::MessageChannel>(std::move(*tls));
        } else {
            Report([](client::ConnReport& r) { r.tls = client::CheckState::Skipped; r.tlsVersion = "Plaintext (loopback diagnostic)"; });
            if (testOnly) return SessionEnd::Tested;
            channelPtr = std::make_unique<net::MessageChannel>(std::move(*sock));
        }
        net::MessageChannel& channel = *channelPtr;
        std::stop_callback onStop(stop, [&channel] { channel.Shutdown(); });
        SetPhase(ConnPhase::Authenticating);
        Report([](client::ConnReport& r) { r.pairing = client::CheckState::Running; });
        auto hs = net::RunClientHandshakeV2(channel, auth.code ? &*auth.code : nullptr, auth.credential ? &*auth.credential : nullptr,
                                            opt_.clientName, 5000, 40'000);
        if (!hs) {
            lastError_ = hs.error().message;
            ORBIT_LOG_WARN("client", "handshake with {}:{} failed: {}", cfg.hostAddress, cfg.port, hs.error().Describe());
            if (hs.error().code == ErrorCode::NotFound) {
                auth.credentialRejected = true;
                auth.credential.reset();
            }
            return Failed(client::ClassifyHandshakeError(hs.error()), [](client::ConnReport& r) { r.pairing = client::CheckState::Failed; });
        }
        Report([&](client::ConnReport& r) {
            r.pairing = client::CheckState::Ok;
            r.usedDeviceCredential = hs->usedDeviceCredential;
            r.error = {};
        });
        auth.authenticated = true;
        everStreamed_ = true;
        if (hs->grant) auth.grant = hs->grant;
        ORBIT_LOG_INFO("client", "authenticated with {}", hs->usedDeviceCredential ? "this device's credential" : "the pairing code");
        ORBIT_LOG_INFO("client", "authenticated; stream h264 {}x{}@{} {} kbps (source {}x{})", hs->config.width, hs->config.height,
                       hs->config.fps, hs->config.bitrateKbps, hs->config.sourceWidth, hs->config.sourceHeight);
        {
            std::lock_guard lock(s_.stateMutex);
            s_.streamCfg = hs->config;
            s_.phase = ConnPhase::Connected;
            s_.connMessage.clear();
            s_.connError = false;
        }
        if (auto hp = AppFile(L"client_history.conf")) {
            auto hist = client::LoadClientHistory(*hp);
            hist.MarkConnected(cfg.hostAddress, cfg.port, security::UnixNow());
            (void)client::SaveClientHistory(*hp, hist);
            s_.hostsRev.fetch_add(1);
        }
        s_.Touch();
        {
            std::lock_guard lock(s_.channelMutex);
            s_.inputGeneration = 0;
            s_.inputEnabled = false;
            s_.inputLockedByHost = false;
            s_.pausedByLocalUse = false;
            (void)s_.held.ReleaseAll();
            s_.channel = &channel;
        }
        for (auto& r : s_.rumble) r = 0;  // R6.0: per-session controller state
        {
            std::lock_guard lock(s_.stateMutex);
            s_.hostGamepad.reset();
        }
        {
            std::lock_guard lock(s_.prefsMutex);
            (void)channel.Send(net::MessageType::ClientPreferences, net::Encode(s_.prefs));
            s_.prefsDirty = false;
        }
        {
            std::lock_guard lock(s_.wakeMutex);
            s_.frames.clear();
        }
        // R5.4.2: clean per-session counter reset so prior sessions/reconnects never leak into this session's Summary.
        m_.ResetSession();
        s_.keyReqBase = 0;
        s_.keyframesAdmitted = 0;
        s_.transport = net::UdpTransportState::TcpOnly;
        s_.udpFallbacks = 0;
        s_.udpRecoveries = 0;
        s_.lastUdpFallback = net::UdpFallbackReason::None;
        {
            std::lock_guard lock(s_.udpStatsMutex);
            s_.udpStats = {};
        }
        s_.inputCaptured = 0;
        s_.inputSent = 0;
        s_.inputSuppressed = 0;
        s_.clearVideo = true;
        std::atomic<bool> sessionOver{false};
        std::string endReason = "connection closed";
        std::mutex endMutex;
        bool autoLaunchSent = false;
        std::string pendingResume;             // R7.0: sent once codec caps are exchanged (or after 1 s)
        std::int64_t pendingResumeDeadlineUs = 0;
        s_.hostEncodeMask = 0;
        bool sawPlaying = false;  // R7.0: Playing reached in this session (GameSelection afterwards = the game ended)
        client::SessionEndCause endCause = client::SessionEndCause::NetworkError;
        std::int64_t lastAwaitKeyRequestUs = 0;

        std::unique_ptr<audio::OpusAudioDecoder> opusDec;
        std::shared_ptr<audio::AudioPlayback> playback;
        {
            std::lock_guard lock(s_.audioMutex);
            if (!s_.audio) {
                if (auto pb = audio::AudioPlayback::Create()) s_.audio = std::shared_ptr<audio::AudioPlayback>(std::move(*pb));
            }
            playback = s_.audio;
            if (playback) {
                playback->ResetSessionStats();
                playback->SetVolume(static_cast<float>(s_.volumePercent.load()) / 100.0f);
                playback->SetMuted(s_.muted.load());
            }
        }

        // R5.3: video/audio/pong arrive on the TLS receiver thread (TCP media) or on the UDP thread. One mutex keeps
        // the keyframe gate, the jitter estimators and the Opus decoder consistent across both paths.
        std::mutex mediaMutex;
        net::KeyframeGate gate;
        net::RttJitterEstimator rttJitter;
        net::TransitJitterEstimator transitJitter;
        m_.rttUs = 0;
        m_.rttJitterUs = 0;
        m_.transitJitterUs = 0;
        auto handleVideo = [&](std::span<const std::uint8_t> payload, std::int64_t now) -> Status {
            auto h = net::DecodeVideoFrameHeader(payload);
            if (!h) return std::unexpected(h.error());
            std::lock_guard mlock(mediaMutex);
            m_.received.Add();
            m_.receivedBytes.Add(payload.size());
            m_.transitMs.AddUs(now - h->sendUs);
            transitJitter.AddPacket(h->sendUs, now);
            m_.transitJitterUs.store(static_cast<std::int64_t>(transitJitter.JitterMs() * 1000.0), std::memory_order_relaxed);
            if (!gate.Admit(h->keyframe)) {
                ++m_.discardedAwaitKey;
                if (now - lastAwaitKeyRequestUs > 500'000) {
                    lastAwaitKeyRequestUs = now;
                    s_.requestKey = true;
                }
                return Ok();
            }
            if (h->keyframe) s_.keyframesAdmitted.fetch_add(1, std::memory_order_release);
            ReceivedFrame f;
            f.header = *h;
            f.bitstream.assign(payload.begin() + net::VideoFrameHeaderMsg::kSize, payload.end());
            f.receivedUs = now;
            bool overflow = false;
            {
                std::lock_guard lock(s_.wakeMutex);
                if (s_.frames.size() >= kFrameQueueCapacity * (s_.streamFps.load(std::memory_order_relaxed) >= 90 ? 2 : 1)) {
                    if (f.header.keyframe) {
                        // Codec-aware recovery: evict stale queued frames and keep the fresh IDR.
                        m_.droppedQueue += s_.frames.size();
                        s_.frames.clear();
                        s_.frames.push_back(std::move(f));
                    } else {
                        m_.droppedQueue += s_.frames.size() + 1;
                        s_.frames.clear();
                        overflow = true;
                    }
                } else {
                    s_.frames.push_back(std::move(f));
                }
                m_.queueDepth = s_.frames.size();
                s_.wake = true;
            }
            s_.wakeCv.notify_one();
            if (overflow) {
                gate.MarkBroken();
                s_.requestKey = true;
            }
            return Ok();
        };
        auto handleAudio = [&](std::span<const std::uint8_t> payload) {
            std::lock_guard mlock(mediaMutex);
            if (!opusDec || !playback) return;
            if (auto ah = net::DecodeAudioFrameHeader(payload)) {
                const auto opusSpan = payload.subspan(net::AudioFrameHeaderMsg::kSize);
                if (auto pcm = opusDec->Decode(opusSpan)) playback->PushDecodedPcm(std::move(*pcm), ah->timestampUs);
            }
        };
        auto handlePong = [&](std::span<const std::uint8_t> payload, std::int64_t now) {
            if (auto p = net::DecodePing(payload)) {
                const std::int64_t rtt = now - p->sendUs;
                if (rtt > 0) {
                    std::lock_guard mlock(mediaMutex);
                    m_.rttUs = rtt;
                    rttJitter.AddRttUs(rtt);
                    m_.rttJitterUs.store(static_cast<std::int64_t>(rttJitter.JitterMs() * 1000.0), std::memory_order_relaxed);
                }
            }
        };

        // R5.3 encrypted UDP media (experimental). TCP-TLS stays the control plane and the fallback.
        std::mutex udpMutex;
        std::shared_ptr<net::udp::UdpMediaClient> udpClient;
        std::atomic<bool> udpActive{false};
        std::atomic<bool> hostUdpV2{false};  // R5.4: the host offer carried kUdpOfferFlagV2
        auto currentUdp = [&] {
            std::lock_guard lock(udpMutex);
            return udpClient;
        };
        auto stopUdp = [&](net::UdpTransportState next, net::UdpFallbackReason reason, bool notifyHost) {
            std::shared_ptr<net::udp::UdpMediaClient> old;
            {
                std::lock_guard lock(udpMutex);
                old.swap(udpClient);
            }
            const bool wasActive = udpActive.exchange(false);
            if (!old && (next != net::UdpTransportState::TcpFallback || s_.transport.load() == net::UdpTransportState::TcpFallback)) {
                s_.transport = next;  // R7.0: also a failed re-probe the Host gave up on: no new fallback
                return;
            }
            s_.transport = next;
            if (next == net::UdpTransportState::TcpFallback) {
                s_.lastUdpFallback = reason;
                ++s_.udpFallbacks;
                ORBIT_LOG_WARN("client", "media transport: falling back to TCP-TLS ({})", net::ToString(reason));
            }
            if (notifyHost) {
                const auto wire = net::ForPeer(reason, hostUdpV2.load(), net::UdpFallbackReason::ClientRxTimeout);
                (void)channel.Send(net::MessageType::UdpStatus, net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Fallback, wire}));
            }
            if (old) {
                const auto us = old->Stats();
                ORBIT_LOG_INFO("client",
                               "udp summary: rx {} dg, lost~{}, frames delivered {} (key {}), incomplete {} [expired {}, reorder {}, superseded {}, evicted {}; missing frags {}], brokenChain {}, keyReq {}, replay {}, auth {}",
                               us.datagramsReceived, us.lostDatagrams, us.framesDelivered, us.keyframesDelivered, us.framesIncomplete,
                               us.incompleteExpired, us.incompleteReorderTimeout, us.incompleteSuperseded, us.incompleteEvicted,
                               us.missingFragmentsAtDrop, us.framesDroppedBrokenChain, us.keyframeRequests, us.replayRejects, us.authFailures);
                old->Stop();
            }
            if (wasActive) s_.requestKey = true;  // frames in flight on UDP may be lost: resume the chain with an IDR
        };
        std::atomic<bool> udpSetupRunning{false};
        std::jthread udpSetup;
        s_.transport = net::UdpTransportState::TcpOnly;
        s_.lastUdpFallback = net::UdpFallbackReason::None;
        {
            std::lock_guard lock(s_.udpStatsMutex);
            s_.udpStats = {};
        }

        std::jthread receiver([&](std::stop_token rst) {
            platform::SetCurrentThreadName(L"orbit-receive");
            std::int64_t lastRx = NowUs(), nextPing = NowUs(), nextStats = NowUs() + 1'000'000, nextUdpLog = NowUs() + 10'000'000;
            std::uint32_t pingId = 0;
            auto end = [&](std::string why, client::SessionEndCause cause = client::SessionEndCause::ProtocolError) {
                std::lock_guard lock(endMutex);
                endReason = std::move(why);
                endCause = cause;
                sessionOver = true;
            };
            while (!rst.stop_requested()) {
                auto msg = channel.Receive(100);
                const std::int64_t now = NowUs();
                if (!msg) { end(msg.error().Describe(), client::SessionEndCause::NetworkError); break; }
                if (*msg) {
                    lastRx = now;
                    auto& mm = **msg;
                    switch (mm.header.type) {
                        case net::MessageType::GameCatalog:
                            if (auto cat = net::DecodeGameCatalog(mm.payload)) {
                                CacheCatalog(cfg.hostAddress, cfg.port, cat->games);
                                {
                                    std::lock_guard lock(s_.stateMutex);
                                    s_.catalog = std::move(cat->games);
                                }
                                s_.catalogRev.fetch_add(1, std::memory_order_release);
                                s_.Touch();
                            }
                            break;
                        case net::MessageType::SessionStatus:
                            if (auto st = net::DecodeSessionStatus(mm.payload)) {
                                {
                                    std::lock_guard lock(s_.stateMutex);
                                    s_.statusDetail = st->detail;
                                    if (st->error != net::SessionError::None || st->state == net::GameSessionState::Playing ||
                                        st->state == net::GameSessionState::LaunchingGame) {
                                        s_.statusError = st->error;
                                    }
                                }
                                s_.gameState = st->state;
                                {  // R7.0: remember the running game for a resume after an unexpected drop
                                    std::lock_guard lock(s_.stateMutex);
                                    if (st->state == net::GameSessionState::Playing) {
                                        sawPlaying = true;
                                        if (!s_.lastLaunchGameId.empty()) s_.resumeGameId = s_.lastLaunchGameId;
                                    } else if (st->state == net::GameSessionState::GameSelection && sawPlaying) {
                                        s_.resumeGameId.clear();  // the game ended normally
                                    }
                                }
                                if (st->state != net::GameSessionState::Playing) {
                                    s_.clearVideo = true;
                                    {
                                        std::lock_guard lock(s_.wakeMutex);
                                        s_.frames.clear();
                                    }
                                    {
                                        std::lock_guard mlock(mediaMutex);
                                        gate.MarkBroken();
                                        transitJitter.Reset();
                                    }
                                    if (playback) playback->Clear();
                                }
                                if (st->state == net::GameSessionState::GameSelection && !opt_.autoGameId.empty() && !autoLaunchSent) {
                                    autoLaunchSent = true;
                                    {
                                        std::lock_guard lock(s_.stateMutex);
                                        s_.lastLaunchGameId = opt_.autoGameId;
                                    }
                                    (void)channel.Send(net::MessageType::LaunchGameRequest,
                                                       net::Encode(net::LaunchGameRequestMsg{opt_.autoGameId}));
                                } else if (st->state == net::GameSessionState::GameSelection && resumeOnConnect_ && !autoLaunchSent && !sawPlaying) {
                                    std::string resume;
                                    {
                                        std::lock_guard lock(s_.stateMutex);
                                        resume = s_.resumeGameId;
                                        s_.lastLaunchGameId = resume;
                                    }
                                    autoLaunchSent = true;
                                    if (!resume.empty()) {
                                        // The Host left the game running on the unexpected drop: the same id attaches to it.
                                        // R7.0: wait (<= 1 s) for the codec handshake so the resumed stream keeps HEVC / AV1.
                                        pendingResume = resume;
                                        pendingResumeDeadlineUs = NowUs() + 1'000'000;
                                    }
                                }
                                s_.Touch();
                            }
                            break;
                        case net::MessageType::AudioConfig:
                            if (auto ac = net::DecodeAudioConfig(mm.payload)) {
                                if (auto d = audio::OpusAudioDecoder::Create()) {
                                    std::lock_guard mlock(mediaMutex);
                                    opusDec = std::move(*d);
                                }
                                if (playback) playback->Clear();
                                ORBIT_LOG_INFO("audio", "client audio ready: opus {} Hz {} ch {} ms", ac->sampleRate, ac->channels, ac->frameMs);
                            }
                            break;
                        case net::MessageType::AudioFrame:
                            handleAudio(mm.payload);
                            break;
                        case net::MessageType::StreamConfig:
                            if (auto sc = net::DecodeStreamConfig(mm.payload)) {
                                {
                                    std::lock_guard lock(s_.stateMutex);
                                    s_.streamCfg = *sc;
                                }
                                s_.streamFps = sc->fps;
                                if (auto u = currentUdp()) u->SetTargetFps(sc->fps);  // R8.1
                                ORBIT_LOG_INFO("client", "stream config updated: {}x{}@{} {}kbps (hostDisplay={}x{}@{}Hz flags=0x{:02X})",
                                               sc->width, sc->height, sc->fps, sc->bitrateKbps, sc->hostDisplayWidth,
                                               sc->hostDisplayHeight, sc->hostDisplayRefreshHz, sc->flags);
                                s_.Touch();
                            }
                            break;
                        case net::MessageType::InputStatus:
                            if (auto is = net::DecodeInputStatus(mm.payload)) {
                                s_.inputEnabled = is->enabled;
                                {
                                    std::lock_guard lock(s_.stateMutex);
                                    s_.inputReason = is->reason;
                                }
                                ORBIT_LOG_INFO("input", "host input status: {} ({})", is->enabled ? "enabled" : "disabled", is->reason);
                                s_.Touch();
                            }
                            break;
                        case net::MessageType::CodecCaps:  // R7.0: only an R7.0 Host sends it (we set kPrefFlagCodecCaps)
                            if (auto cc = net::DecodeCodecCaps(mm.payload)) {
                                s_.hostEncodeMask = static_cast<std::uint8_t>(cc->mask | kCodecMaskH264);
                                const net::CodecCapsMsg mine{s_.decodeMask.load(), s_.codecPreference.load()};
                                (void)channel.Send(net::MessageType::CodecCaps, net::Encode(mine));
                                s_.codecCapsDirty = false;
                                ORBIT_LOG_INFO("client", "codec negotiation: host encodes {}, this PC hardware-decodes {}, preference {}",
                                               CodecMaskText(s_.hostEncodeMask.load()), CodecMaskText(mine.mask), mine.preference);
                                s_.Touch();
                            }
                            break;
                        case net::MessageType::GamepadRumble:  // R6.0: applied by the gamepad thread while forwarding
                            if (auto r = net::DecodeGamepadRumble(mm.payload)) {
                                s_.rumble[r->slot] = static_cast<std::uint16_t>((r->largeMotor << 8) | r->smallMotor);
                            }
                            break;
                        case net::MessageType::GamepadHostStatus:
                            if (auto g = net::DecodeGamepadHostStatus(mm.payload)) {
                                bool changed = false;
                                {
                                    std::lock_guard lock(s_.stateMutex);
                                    changed = !s_.hostGamepad || s_.hostGamepad->backend != g->backend ||
                                              s_.hostGamepad->connectedSlots != g->connectedSlots;
                                    s_.hostGamepad = *g;
                                }
                                if (changed) {
                                    ORBIT_LOG_INFO("gamepad", "host virtual controllers: {} (slots 0x{:X})", net::ToString(g->backend), g->connectedSlots);
                                    s_.Touch();
                                }
                            }
                            break;
                        case net::MessageType::InputDiagnostics:
                            if (auto d = net::DecodeInputDiagnostics(mm.payload)) {
                                const bool hostLocked = d->state != net::InputState::Active;
                                const bool paused = d->state == net::InputState::SuspendedLocalActivity;
                                const bool prevPaused = s_.pausedByLocalUse.exchange(paused);
                                bool prevLocked;
                                {
                                    std::lock_guard lock(s_.channelMutex);
                                    prevLocked = s_.inputLockedByHost.exchange(hostLocked);
                                    if (hostLocked || s_.inputGeneration != d->generation) (void)s_.held.ReleaseAll();
                                    s_.inputGeneration = d->generation;
                                    s_.inputEnabled = !hostLocked;
                                }
                                if (hostLocked && !paused && (!prevLocked || prevPaused) && s_.hwnd) {
                                    ::PostMessageW(s_.hwnd, WM_APP_SET_CAPTURE, 0, 0);
                                }
                                bool changed = false;
                                {
                                    std::lock_guard lock(s_.stateMutex);
                                    changed = !s_.inputDiag || s_.inputDiag->state != d->state;
                                    s_.inputDiag = *d;
                                }
                                if (changed || hostLocked != prevLocked) {
                                    ORBIT_LOG_INFO("input", "host input state: {}", net::ToString(d->state));
                                    s_.Touch();
                                }
                            }
                            break;
                        case net::MessageType::VideoFrame:
                            if (auto st = handleVideo(mm.payload, now); !st) {
                                end(st.error().Describe());
                                return;
                            }
                            break;
                        case net::MessageType::Ping: (void)channel.Send(net::MessageType::Pong, mm.payload); break;
                        case net::MessageType::Pong:
                            handlePong(mm.payload, now);
                            break;
                        case net::MessageType::UdpOffer: {
                            auto offer = net::DecodeUdpOffer(mm.payload);
                            if (!offer) { end(offer.error().Describe()); return; }
                            if (udpSetupRunning.load()) {  // already probing an earlier offer
                                security::SecureZero(offer->key.data(), offer->key.size());
                                break;
                            }
                            if (udpSetup.joinable()) udpSetup.join();  // finished earlier attempt
                            if (!cfg.useTls || !s_.preferUdp.load() || currentUdp()) {
                                if (!cfg.useTls || !s_.preferUdp.load()) {
                                    (void)channel.Send(net::MessageType::UdpStatus,
                                                       net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Fallback, net::UdpFallbackReason::DisabledByUser}));
                                }
                                security::SecureZero(offer->key.data(), offer->key.size());
                                break;
                            }
                            // R7.0: an offer while media runs on TCP-TLS after a fallback is the Host's re-probe.
                            const bool reprobe = s_.transport.load() == net::UdpTransportState::TcpFallback;
                            s_.transport = net::UdpTransportState::Probing;
                            udpSetupRunning = true;
                            // Probe on its own thread: the TLS receiver keeps serving control and TCP media meanwhile.
                            udpSetup = std::jthread([&, o = *offer, reprobe](std::stop_token) mutable {
                                platform::SetCurrentThreadName(L"orbit-udp-setup");
                                struct Done {
                                    std::atomic<bool>& f;
                                    ~Done() { f = false; }
                                } done{udpSetupRunning};
                                net::udp::UdpMediaClient::Callbacks cb;
                                cb.onVideo = [&](std::vector<std::uint8_t> payload, bool) { (void)handleVideo(payload, NowUs()); };
                                cb.onAudio = [&](std::span<const std::uint8_t> payload) { handleAudio(payload); };
                                cb.onPong = [&](std::span<const std::uint8_t> payload) { handlePong(payload, NowUs()); };
                                // R5.4: the reassembler already drops the broken P-chain and only resumes on a complete
                                // keyframe; its KeyframeRequestPolicy decides when to (re)send the request (cooldown,
                                // deferral, retry). R5.3 discarded requests inside a 300 ms cooldown and never retried.
                                cb.onVideoLoss = [&] { s_.requestKeyUdp = true; };
                                const bool v2 = (o.flags & net::kUdpOfferFlagV2) != 0;
                                hostUdpV2 = v2;
                                net::udp::ReassemblyLimits limits;
                                limits.startAwaitingKeyframe = v2;  // a v2 host restarts the chain with an IDR on activation
                                limits.nackEnabled = v2;            // R5.4 host keeps a retransmit buffer
                                std::string udpHost = cfg.hostAddress;
                                std::unique_ptr<net::udp::UdpSocket> directSocket;
                                if (directLink_) {
                                    udpHost = net::Ipv4Endpoint{directLink_->Peer().ip, 0}.ToString();
                                    udpHost.resize(udpHost.rfind(':'));
                                    o.port = directLink_->Peer().port;
                                    directSocket = directLink_->OpenMediaSocket();
                                }
                                auto c = net::udp::UdpMediaClient::Create(udpHost, o, std::move(cb), limits, std::move(directSocket));
                                security::SecureZero(o.key.data(), o.key.size());
                                if (!c) {
                                    ORBIT_LOG_WARN("client", "UDP media unavailable: {}", c.error().Describe());
                                    s_.transport = net::UdpTransportState::TcpFallback;
                                    if (!reprobe) {
                                        s_.lastUdpFallback = net::UdpFallbackReason::SocketError;
                                        ++s_.udpFallbacks;
                                    }
                                    (void)channel.Send(net::MessageType::UdpStatus,
                                                       net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Fallback, net::UdpFallbackReason::SocketError}));
                                    return;
                                }
                                std::shared_ptr<net::udp::UdpMediaClient> client(std::move(*c));
                                if (auto st = client->Probe(1500); !st) {
                                    client->Stop();
                                    ORBIT_LOG_WARN("client", "UDP probe failed, media stays on TCP-TLS: {}", st.error().Describe());
                                    s_.transport = net::UdpTransportState::TcpFallback;
                                    if (!reprobe) {
                                        s_.lastUdpFallback = net::UdpFallbackReason::ProbeTimeout;
                                        ++s_.udpFallbacks;
                                    }
                                    (void)channel.Send(net::MessageType::UdpStatus,
                                                       net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Fallback, net::UdpFallbackReason::ProbeTimeout}));
                                    return;
                                }
                                client->ActivateVideo(NowUs());
                                {
                                    std::lock_guard lock(udpMutex);
                                    udpClient = client;
                                }
                                {   // R8.1: after publishing, so a StreamConfig racing with this setup is never missed
                                    std::lock_guard lock(s_.stateMutex);
                                    client->SetTargetFps(s_.streamCfg.fps);
                                }
                                udpActive = true;
                                s_.transport = net::UdpTransportState::UdpActive;
                                const auto ms = client->Stats();
                                if (reprobe) {
                                    ++s_.udpRecoveries;
                                    ORBIT_LOG_INFO("client", "media transport: UDP-GCM recovered after re-probe (recoveries={}, fallbacks={})",
                                                   s_.udpRecoveries.load(), s_.udpFallbacks.load());
                                }
                                ORBIT_LOG_INFO("client", "media transport: UDP-GCM active (control stays on TLS; host v2={}, rcvbuf={} sndbuf={})",
                                               v2, ms.rcvBufBytes, ms.sndBufBytes);
                                (void)channel.Send(net::MessageType::UdpStatus,
                                                   net::Encode(net::UdpStatusMsg{net::UdpStatusCode::Active, net::UdpFallbackReason::None}));
                            });
                            security::SecureZero(offer->key.data(), offer->key.size());
                            break;
                        }
                        case net::MessageType::UdpStatus:
                            if (auto us = net::DecodeUdpStatus(mm.payload)) {
                                if (us->code == net::UdpStatusCode::Fallback) {
                                    ORBIT_LOG_INFO("client", "host switched media back to TCP-TLS ({})", net::ToString(us->reason));
                                    stopUdp(net::UdpTransportState::TcpFallback, us->reason, false);
                                }
                            } else {
                                end(us.error().Describe());
                                return;
                            }
                            break;
                        case net::MessageType::Disconnect: {
                            auto r = net::DecodeU8(mm.payload, 5);
                            static_assert(static_cast<std::uint8_t>(net::DisconnectReason::HostStopped) == 3);  // ClassifyHostDisconnect
                            const auto cause = client::ClassifyHostDisconnect(r ? *r : 0);
                            end(cause == client::SessionEndCause::HostStopped ? "the host stopped the session" : "the host closed the session", cause);
                            return;
                        }
                        default:
                            end(std::format("protocol error: unexpected message type {}", static_cast<int>(mm.header.type)));
                            return;
                    }
                }
                if (s_.requestKeyUdp.exchange(false)) {
                    ++m_.keyframeRequests;
                    (void)channel.Send(net::MessageType::KeyframeRequest, net::EncodeU8(static_cast<std::uint8_t>(net::KeyframeReason::FramesDropped)));
                }
                if (s_.requestKey.exchange(false)) {
                    ++m_.keyframeRequests;
                    {
                        std::lock_guard mlock(mediaMutex);
                        gate.MarkBroken();
                    }
                    (void)channel.Send(net::MessageType::KeyframeRequest, net::EncodeU8(static_cast<std::uint8_t>(net::KeyframeReason::FramesDropped)));
                }
                if (s_.prefsDirty.exchange(false)) {
                    std::lock_guard lock(s_.prefsMutex);
                    (void)channel.Send(net::MessageType::ClientPreferences, net::Encode(s_.prefs));
                }
                if (s_.codecCapsDirty.exchange(false) && s_.hostEncodeMask.load() != 0) {
                    (void)channel.Send(net::MessageType::CodecCaps, net::Encode(net::CodecCapsMsg{s_.decodeMask.load(), s_.codecPreference.load()}));
                }
                if (!pendingResume.empty() && (s_.hostEncodeMask.load() != 0 || now > pendingResumeDeadlineUs)) {
                    ORBIT_LOG_INFO("client", "auto-reconnect: resuming game '{}' on the host", pendingResume);
                    (void)channel.Send(net::MessageType::LaunchGameRequest, net::Encode(net::LaunchGameRequestMsg{pendingResume}));
                    pendingResume.clear();
                }
                if (now - lastRx > 12'000'000) {
                    ORBIT_LOG_WARN("client", "session terminated involuntarily: reason=inactivity-timeout detail=no data from host for 12 s");
                    end("host timed out (no data for 12 s)", client::SessionEndCause::NetworkError);
                    return;
                }
                if (udpActive.load()) {
                    auto u = currentUdp();
                    const auto us = u ? u->Stats() : net::udp::MediaCounters{};
                    if (us.lastRxUs > lastRx) lastRx = us.lastRxUs;  // authenticated UDP media keeps the session alive too
                    {
                        std::lock_guard lock(s_.udpStatsMutex);
                        s_.udpStats = us;
                    }
                    if (u) u->SetRttUs(m_.rttUs.load());
                    if (!s_.preferUdp.load()) {
                        // The user switched UDP off: the updated ClientPreferences tells the host; stop locally now.
                        stopUdp(net::UdpTransportState::TcpOnly, net::UdpFallbackReason::DisabledByUser, false);
                    } else if (!u || now - us.lastRxUs > net::kClientUdpSilenceUs) {  // R7.0: 2 -> 4.5 s, short blips stay on UDP
                        stopUdp(net::UdpTransportState::TcpFallback, net::UdpFallbackReason::ClientRxTimeout, true);
                    } else if (u->VideoStalled(now)) {
                        // R5.4: ping/audio alive on UDP, video fragments arriving, but no complete frame for 3 s.
                        ORBIT_LOG_WARN("client", "UDP video stalled: fragments keep arriving but no complete frame for 3 s");
                        stopUdp(net::UdpTransportState::TcpFallback, net::UdpFallbackReason::VideoStalled, true);
                    } else if (now >= nextUdpLog) {
                        nextUdpLog = now + 10'000'000;
                        ORBIT_LOG_INFO("client",
                                       "udp: rx {} dg, lost~{}, delivered {} (key {}), incomplete {} [expired {}, reorder {}, superseded {}, evicted {}; missing frags {}], brokenChain {}, keyReq {}, awaitingKey {}, fec {} (rejected {}), nack {}/{} frags ({} frames)",
                                       us.datagramsReceived, us.lostDatagrams, us.framesDelivered, us.keyframesDelivered, us.framesIncomplete,
                                       us.incompleteExpired, us.incompleteReorderTimeout, us.incompleteSuperseded, us.incompleteEvicted,
                                       us.missingFragmentsAtDrop, us.framesDroppedBrokenChain, us.keyframeRequests, us.awaitingKeyframe, us.fecRecovered,
                                       us.fecRejected, us.nackRecoveredFragments, us.nackRequestedFragments, us.nackRecoveredFrames);
                    }
                }
                if (now >= nextPing) {
                    const auto ping = net::Encode(net::PingMsg{pingId++, now});
                    auto u = udpActive.load() ? currentUdp() : nullptr;
                    if (!u || !u->SendPing(ping)) (void)channel.Send(net::MessageType::Ping, ping);
                    nextPing = now + 1'000'000;
                }
                if (now >= nextStats) {
                    net::ClientStatsMsg st;
                    st.receivedFpsX100 = static_cast<std::uint32_t>(m_.received.PerSecond() * 100);
                    st.decodedFpsX100 = static_cast<std::uint32_t>(m_.decoded.PerSecond() * 100);
                    st.renderedFpsX100 = static_cast<std::uint32_t>(m_.rendered.PerSecond() * 100);
                    st.droppedFrames = static_cast<std::uint32_t>(m_.droppedQueue + m_.droppedDecodeError);
                    st.decodeUsAvg = static_cast<std::uint32_t>(m_.decodeMs.Get().avgMs * 1000);
                    st.rttUs = static_cast<std::uint32_t>(m_.rttUs.load());
                    (void)channel.Send(net::MessageType::ClientStats, net::Encode(st));
                    nextStats = now + 1'000'000;
                }
            }
        });

        // R6.0: controllers are polled and forwarded on their own thread; stopped first at the end of the session
        // (it sends "disconnected" for every forwarded pad while the channel is still up).
        std::jthread gamepadThread([this](std::stop_token gst) { RunGamepadForwarding(s_, gst); });

        const std::int64_t sessionStart = NowUs();
        std::int64_t nextSummary = sessionStart + 1'000'000;
        while (!stop.stop_requested() && !sessionOver) {
            std::this_thread::sleep_for(20ms);
            const std::int64_t now = NowUs();
            if (now >= nextSummary) {
                SampleSummary(summary);
                nextSummary += 1'000'000;
                if (opt_.exitAfterSeconds && now - sessionStart >= static_cast<std::int64_t>(opt_.exitAfterSeconds) * 1'000'000) {
                    exitDeadlineReached_ = true;
                    break;
                }
            }
        }
        gamepadThread.request_stop();
        gamepadThread.join();
        {
            std::lock_guard lock(s_.channelMutex);
            s_.channel = nullptr;
        }
        receiver.request_stop();
        (void)channel.Send(net::MessageType::Disconnect, net::EncodeU8(static_cast<std::uint8_t>(net::DisconnectReason::ClientClosed)));
        channel.Shutdown();
        receiver.join();
        if (udpSetup.joinable()) udpSetup.join();
        stopUdp(net::UdpTransportState::TcpOnly, net::UdpFallbackReason::None, false);
        s_.clearVideo = true;
        {
            std::lock_guard lock(s_.wakeMutex);
            s_.frames.clear();
        }
        {
            std::lock_guard lock(endMutex);
            lastError_ = endReason;
        }
        if (!stop.stop_requested() && !exitDeadlineReached_) {
            lastErr_ = {client::ConnStage::Session, client::ConnFailure::ConnectionLost, 0, lastError_};
            Report([&](client::ConnReport& r) { r.error = lastErr_; });
        }
        if (playback) {
            const auto as = playback->Stats();
            ORBIT_LOG_INFO("audio", "session audio: played={} packets underruns={} silent-gaps={} prebuffer-starts={} overflow-drops={}",
                           as.framesPlayed, as.underruns, as.sourceGaps, as.prebufferWaits, as.droppedOverflow);
        }
        ORBIT_LOG_INFO("client", "stream session ended: {}", lastError_);
        ORBIT_LOG_INFO("input", "client input summary: captured {} sent {} held-back (not authorised) {}", s_.inputCaptured.load(),
                       s_.inputSent.load(), s_.inputSuppressed.load());
        lastEndCause_ = stop.stop_requested() ? client::SessionEndCause::UserDisconnect : endCause;  // R7.0
        ORBIT_LOG_INFO("client", "session end cause: {}", client::ToString(lastEndCause_));
        s_.Touch();
        return (stop.stop_requested() || exitDeadlineReached_) ? SessionEnd::Fatal : SessionEnd::Streamed;
    }

    void SampleSummary(RunSummary& s) {
        SystemSample sys;
        {
            std::lock_guard lock(s_.sysMutex);
            sys = s_.sys;
        }
        s.recvFps.push_back(m_.received.PerSecond());
        s.renderFps.push_back(m_.rendered.PerSecond());
        s.kbps.push_back(m_.receivedBytes.PerSecond() * 8 / 1000);
        if (auto d = m_.decodeMs.Get(); d.samples) s.decodeMs.push_back(d.avgMs);
        if (auto r = m_.renderMs.Get(); r.samples) s.renderMs.push_back(r.avgMs);
        if (auto t = m_.transitMs.Get(); t.samples) s.transitMs.push_back(t.avgMs);
        if (auto c = m_.captureToPresentMs.Get(); c.samples) {
            s.capToPresentMs.push_back(c.avgMs);
            s.capToPresentMax.push_back(c.maxMs);
        }
        s.cpu.push_back(sys.process.cpuPercent);
        s.gpuDec.push_back(sys.gpu.videoDecode);
        if (auto p = m_.patternToPresentMs.Get(); p.samples) {
            s.patternToPresent.push_back(p.avgMs);
            s.patternToPresentMax.push_back(p.maxMs);
        }
        if (auto p = m_.patternToCaptureMs.Get(); p.samples) s.patternToCapture.push_back(p.avgMs);
        s.probesOk = m_.probesOk;
        s.probesFailed = m_.probesFailed;
        s.framesRendered = m_.framesRendered;
        s.dropped = m_.droppedQueue + m_.droppedDecodeError;
        s.framesDecoded = m_.framesDecodedTotal;
        s.discardedAwaitKey = m_.discardedAwaitKey;
        s.keyframeRequests = m_.keyframeRequests;
        s.decodeErrors = m_.droppedDecodeError;
    }

    const Options& opt_;
    Shared& s_;
    ClientMeters& m_;
    std::string lastError_;
    client::ConnError lastErr_;  // R4.2: the classified reason of the last failure
    bool exitDeadlineReached_ = false;
    bool everStreamed_ = false;
    std::string lastDirectOffer_;                   // R8.1: single-use Mode B offer already consumed
    std::shared_ptr<net::DirectLink> directLink_;  // R8.0: set while a Direct-P2P session runs
    client::SessionEndCause lastEndCause_ = client::SessionEndCause::NetworkError;  // R7.0
    bool resumeOnConnect_ = false;  // R7.0: this connection is an auto-reconnect; resume the game if one ran
};

// ---- render thread ---------------------------------------------------------------------

std::wstring RegistryString(HKEY root, const wchar_t* key, const wchar_t* value) {
    wchar_t buf[256]{};
    DWORD size = sizeof(buf);
    if (::RegGetValueW(root, key, value, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return {};
    std::wstring s(buf);
    while (!s.empty() && s.back() == L' ') s.pop_back();
    while (!s.empty() && s.front() == L' ') s.erase(s.begin());
    return s;
}

std::wstring OsVersionText() {
    const wchar_t* key = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    const std::wstring build = RegistryString(HKEY_LOCAL_MACHINE, key, L"CurrentBuildNumber");
    std::wstring product = RegistryString(HKEY_LOCAL_MACHINE, key, L"ProductName");
    const std::wstring display = RegistryString(HKEY_LOCAL_MACHINE, key, L"DisplayVersion");
    if (!build.empty() && _wtoi(build.c_str()) >= 22000) {  // the registry still says "Windows 10" on 11
        if (auto p = product.find(L"Windows 10"); p != std::wstring::npos) product.replace(p, 10, L"Windows 11");
    }
    return std::format(L"{} {} (build {})", product, display, build);
}

class Presenter {
public:
    Presenter(const Options& opt, Shared& s, ClientMeters& meters, client::ClientSettings& settings,
              std::filesystem::path settingsPath)
        : opt_(opt), s_(s), m_(meters), settings_(settings), settingsPath_(std::move(settingsPath)), shell_(settings), ui_(canvas_) {}

    void Run(std::stop_token stop) {
        platform::SetCurrentThreadName(L"orbit-render");
        platform::ComScope com;
        const bool mfOk = SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_LITE));
        bool warp = false;
        auto d3d = platform::CreateClientD3D11Device(&warp);
        if (!d3d) {
            ORBIT_LOG_ERROR("client", "no Direct3D 11 device: {}", d3d.error().Describe());
            ::MessageBoxW(s_.hwnd,
                          client::L(L"OrbitStream could not start Direct3D 11 on this computer. Update the graphics driver and try again.",
                                    L"O OrbitStream não conseguiu iniciar o Direct3D 11 neste computador. Atualize o driver de vídeo e tente novamente."),
                          L"OrbitStream", MB_ICONERROR);
            ::PostMessageW(s_.hwnd, WM_CLOSE, 0, 0);
            if (mfOk) ::MFShutdown();
            return;
        }
        d3d_ = *d3d;
        auto renderer = renderer::D3D11Renderer::Create(s_.hwnd, d3d_);
        if (!renderer) {
            ORBIT_LOG_ERROR("client", "renderer: {}", renderer.error().Describe());
            ::PostMessageW(s_.hwnd, WM_CLOSE, 0, 0);
            if (mfOk) ::MFShutdown();
            return;
        }
        renderer_ = std::move(*renderer);
        model_.gpu = platform::ProbeGpu(d3d_, warp);
        model_.osVersion = OsVersionText();
        model_.cpuName = RegistryString(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString");
        const auto dispInfo = platform::QueryClientDisplayInfo(s_.hwnd);
        model_.displayW = dispInfo.currentWidth;
        model_.displayH = dispInfo.currentHeight;
        model_.displayHz = dispInfo.currentRefreshHz;
        model_.tearingSupported = renderer_->TearingSupported();
        SYSTEM_INFO si{};
        ::GetSystemInfo(&si);
        model_.recommendation = platform::RecommendProfile(model_.gpu, model_.displayW, model_.displayH, si.dwNumberOfProcessors,
                                                           dispInfo.currentRefreshHz);
        ORBIT_LOG_INFO("client", "display {}x{}@{}Hz (native {}x{}@{}Hz, aspect={}, dpi={})",
                       dispInfo.currentWidth, dispInfo.currentHeight, dispInfo.currentRefreshHz,
                       dispInfo.nativeWidth, dispInfo.nativeHeight, dispInfo.nativeRefreshHz,
                       dispInfo.aspectRatio, dispInfo.dpi);
        ORBIT_LOG_INFO("client", "gpu '{}' vendor={} driver={} fl={} warp={} dxva-h264={} 1080p={} 4k={} -> {} {}x{}@{} ({})",
                       model_.gpu.adapterName, platform::VendorName(model_.gpu.vendorId), model_.gpu.driverVersion,
                       platform::FeatureLevelName(model_.gpu.featureLevel), model_.gpu.warp, model_.gpu.h264DecodeProfile,
                       model_.gpu.h264Decode1080p, model_.gpu.h264Decode2160p, static_cast<int>(model_.recommendation.profile),
                       model_.recommendation.width, model_.recommendation.height, model_.recommendation.fps,
                       model_.recommendation.reason);
        if (mfOk) {
            auto dec = decoder::MfH264Decoder::Create(d3d_.device.Get(), true, settings_.decoder == client::DecoderChoice::Software);
            if (dec) {
                decoder_ = std::move(*dec);
                model_.softwareDecode = decoder_->Backend() == decoder::DecodeBackend::Software;
                // R7.0: advertise HEVC / AV1 only with a confirmed DXVA profile + D3D11 MF decoder (an i5-3470 stays H.264).
                s_.decodeMask = model_.softwareDecode ? kCodecMaskH264 : decoder::ProbeHardwareDecodeMask(d3d_.device.Get());
                ORBIT_LOG_INFO("client", "hardware video decode: {}", CodecMaskText(s_.decodeMask.load()));
                if (model_.softwareDecode) {
                    model_.decoderNote = settings_.decoder == client::DecoderChoice::Software
                                             ? client::L(L"Software decoding selected in Settings.", L"Decodificação por software selecionada nas Configurações.")
                                             : std::format(L"{} {}", client::L(L"No hardware H.264 decoder:", L"Sem decodificador H.264 por hardware:"),
                                                           Wd(decoder_->FallbackReason()));
                }
            } else {
                model_.decoderAvailable = false;
                model_.decoderNote = Wd(dec.error().Describe());
                ORBIT_LOG_ERROR("client", "no H.264 decoder: {}", dec.error().Describe());
            }
        } else {
            model_.decoderAvailable = false;
            model_.decoderNote = client::L(L"Media Foundation is not available (Windows N edition without the Media Feature Pack?).",
                                           L"Media Foundation indisponível (Windows edição N sem o Media Feature Pack?).");
        }
        ORBIT_LOG_INFO("client", "renderer: '{}' tearing={} decoder={}", platform::AdapterName(d3d_.adapter.Get()),
                       renderer_->TearingSupported(), !model_.decoderAvailable ? "none" : model_.softwareDecode ? "software" : "hardware");
        if (opt_.startPage) shell_.Navigate(*opt_.startPage);
        ApplySettings(false);

        ui_.getClipboard = [this] { return ReadClipboard(); };
        ui_.setClipboard = [this](std::wstring_view t) { WriteClipboard(t); };
        s_.a11y->onActivate = [this](std::uint64_t id) {
            ui::InputEvent e;
            e.type = ui::InputEvent::Type::Activate;
            e.target = id;
            s_.PushEvent(e);
        };
        s_.a11y->onFocus = [this](std::uint64_t id) {
            ui::InputEvent e;
            e.type = ui::InputEvent::Type::Focus;
            e.target = id;
            s_.PushEvent(e);
        };

        std::vector<ui::InputEvent> events;
        std::deque<ReceivedFrame> frames;
        std::uint64_t seenStateRev = ~0ull, seenHostsRev = ~0ull, seenCatalogRev = ~0ull;
        bool dirty = true;
        std::vector<decoder::DecodedFrame> decoded;
        bool decoderBroken = false;
        std::uint64_t brokenKeyEpoch = 0;  // R5.4.1: keyframesAdmitted when the decoder broke
        std::int64_t lastKeyRequestUs = 0, lastStatsDrawUs = 0;
        bool pendingNewFrame = false;  // R8.1: decoded, held back by the smoothing pacer
        while (!stop.stop_requested()) {
            {
                std::unique_lock lock(s_.wakeMutex);
                const int delay = dirty ? 0 : ui_.NextRedrawDelayMs();
                auto ready = [&] { return s_.wake || !s_.frames.empty() || stop.stop_requested(); };
                if (delay < 0) s_.wakeCv.wait_for(lock, 1000ms, ready);  // static screen: sleep (1 s safety tick)
                else if (delay > 0) s_.wakeCv.wait_for(lock, std::chrono::milliseconds(delay), ready);
                s_.wake = false;
                events.swap(s_.events);
                frames.swap(s_.frames);
                m_.queueDepth = 0;
            }
            if (stop.stop_requested()) break;
            const std::int64_t now = NowUs();
            if (!events.empty()) dirty = true;
            if (ui_.NextRedrawDelayMs() == 0) dirty = true;
            if (s_.toggleOverlay.exchange(false)) {
                if (shell_.CurrentPage() == client::Page::Stream) shell_.ToggleOverlay();
                dirty = true;
            }
            if (s_.toggleQuick.exchange(false)) {
                if (shell_.CurrentPage() == client::Page::Stream) shell_.ToggleQuickOverlay();
                dirty = true;
            }
            if (s_.toggleStats.exchange(false)) {
                settings_.showStatsOverlay = !settings_.showStatsOverlay;
                SaveSettings();
                dirty = true;
            }
            if (s_.resized.exchange(false)) {
                if (auto st = renderer_->Resize(s_.pxW, s_.pxH); !st) ORBIT_LOG_WARN("client", "resize: {}", st.error().Describe());
                dirty = true;
            }
            if (s_.displayChanged.exchange(false)) {
                const auto di = platform::QueryClientDisplayInfo(s_.hwnd);
                if (di.currentWidth >= 640 && di.currentHeight >= 480) {
                    model_.displayW = di.currentWidth;
                    model_.displayH = di.currentHeight;
                    model_.displayHz = di.currentRefreshHz;
                    model_.recommendation = platform::RecommendProfile(model_.gpu, model_.displayW, model_.displayH,
                                                                       si.dwNumberOfProcessors, di.currentRefreshHz);
                    ApplySettings(false);
                }
                dirty = true;
            }
            if (const auto r = s_.stateRev.load(std::memory_order_acquire); r != seenStateRev) {
                seenStateRev = r;
                dirty = true;
            }
            if (const auto r = s_.hostsRev.load(); r != seenHostsRev) {
                seenHostsRev = r;
                LoadHosts();
                dirty = true;
            }
            if (const auto r = s_.catalogRev.load(std::memory_order_acquire); r != seenCatalogRev) {
                seenCatalogRev = r;
                RebuildGames();
                dirty = true;
            }
            if (s_.clearVideo.exchange(false)) {
                lastFrame_ = {};
                if (decoder_) (void)decoder_->Flush();
                decoderBroken = false;
                dirty = true;
            }
            // R7.0: follow the negotiated codec (StreamConfig.codec); a new decoder waits for the next keyframe.
            if (decoder_) {
                std::uint8_t sc = 1;
                {
                    std::lock_guard lock(s_.stateMutex);
                    sc = s_.streamCfg.codec;
                }
                const VideoCodec want = (sc >= 1 && sc <= 3) ? static_cast<VideoCodec>(sc) : VideoCodec::H264;
                if (want != decoder_->Codec() && want != failedCodec_) {
                    auto dec = decoder::MfH264Decoder::Create(d3d_.device.Get(), true, settings_.decoder == client::DecoderChoice::Software, want);
                    if (dec) {
                        ORBIT_LOG_INFO("client", "decoder switched to {}", CodecDisplayName(want));
                        decoder_ = std::move(*dec);
                        model_.softwareDecode = decoder_->Backend() == decoder::DecodeBackend::Software;
                        failedCodec_ = static_cast<VideoCodec>(0);
                        decoderBroken = true;
                        brokenKeyEpoch = s_.keyframesAdmitted.load(std::memory_order_acquire);
                        s_.requestKey = true;
                        lastKeyRequestUs = now;
                    } else {
                        failedCodec_ = want;
                        ORBIT_LOG_ERROR("client", "cannot create a {} decoder: {}", CodecDisplayName(want), dec.error().Describe());
                    }
                }
                model_.codecName = Wd(std::string(CodecDisplayName(decoder_->Codec())));
                model_.codecPath = Wd(CodecPathLabel(decoder_->Codec(), model_.softwareDecode));
            }
            // Decode everything received; only the newest picture is presented.
            bool newFrame = std::exchange(pendingNewFrame, false);
            for (auto& f : frames) {
                if (!decoder_) break;
                if (decoderBroken && !f.header.keyframe) {
                    ++m_.discardedAwaitKey;
                    // The request (or its keyframe) may have been lost: ask again, unless an IDR was already admitted
                    // after the break and is queued behind these frames (re-asking would re-break the gate: R5.4.1).
                    if (now - lastKeyRequestUs > 500'000 && s_.keyframesAdmitted.load(std::memory_order_acquire) == brokenKeyEpoch) {
                        s_.requestKey = true;
                        lastKeyRequestUs = now;
                    }
                    continue;
                }
                decoderBroken = false;
                decoded.clear();
                const std::int64_t decodeStartUs = NowUs();
                if (f.receivedUs > 0 && decodeStartUs >= f.receivedUs) {
                    m_.decodeQueueMs.AddUs(decodeStartUs - f.receivedUs);
                }
                StopWatch dw;
                auto st = decoder_->Decode(f.bitstream.data(), f.bitstream.size(), f.header.captureUs, decoded);
                m_.decodeMs.AddUs(dw.ElapsedUs());
                if (!st) {
                    ORBIT_LOG_WARN("client", "decode error (frame {}): {}", f.header.frameNumber, st.error().Describe());
                    ++m_.droppedDecodeError;
                    (void)decoder_->Flush();
                    decoderBroken = true;
                    brokenKeyEpoch = s_.keyframesAdmitted.load(std::memory_order_acquire);
                    if (now - lastKeyRequestUs > 300'000) {
                        s_.requestKey = true;
                        lastKeyRequestUs = now;
                    }
                } else if (!decoded.empty()) {
                    m_.decoded.Add(decoded.size());
                    m_.framesDecodedTotal += decoded.size();
                    m_.droppedSuperseded += decoded.size() - 1;
                    m_.captureToDecodedMs.AddUs(NowUs() - f.header.captureUs);
                    lastFrame_ = std::move(decoded.back());
                    lastCaptureUs_ = f.header.captureUs;
                    newFrame = true;
                }
            }
            const std::size_t burstCount = frames.size();
            frames.clear();
            // Live numbers on screen (overlay, diagnostics, stats strip) refresh at 1 Hz with the video.
            if (newFrame && now - lastStatsDrawUs > 1'000'000) lastStatsDrawUs = now;
            if (s_.minimized.load()) {
                dirty = false;  // nothing is drawn while minimized
                events.clear();
                continue;
            }
            if (dirty || newFrame) {
                if (newFrame && events.empty()) {
                    const std::uint32_t targetFps = model_.streamConfig.fps ? model_.streamConfig.fps : 60u;
                    pacer_.SetTargetFps(targetFps);
                    // R8.1: from 90 fps an 8-11 ms interval leaves nothing to smooth: always present at once.
                    pacer_.SetMode(settings_.lowLatencyPacing || targetFps >= 90 ? FramePacingMode::LowLatency : FramePacingMode::Balanced);
                    const auto pace = pacer_.Evaluate(NowUs(), burstCount > 0 ? burstCount : 1u);
                    if (!pace.presentNow && !pace.skipStaleDecoded && pace.waitUs > 0 && pace.waitUs <= 8000) {
                        // R8.1: event-driven. The wait never holds back decoding: a frame or an input arriving meanwhile
                        // (checked at least every millisecond) goes first, and the newest picture is shown when due.
                        const std::int64_t due = NowUs() + pace.waitUs;
                        bool interrupted = false;
                        for (std::int64_t t = NowUs(); t < due && !interrupted; t = NowUs()) {
                            pacerSleeper_.SleepUntilUs(std::min(due, t + 1000));
                            std::lock_guard lock(s_.wakeMutex);
                            interrupted = s_.wake || !s_.frames.empty() || stop.stop_requested();
                        }
                        if (interrupted) {
                            pendingNewFrame = true;
                            continue;
                        }
                    }
                }
                Present(events, newFrame);
                events.clear();
                dirty = false;
            }
        }
        decoder_.reset();
        lastFrame_ = {};
        covers_.clear();
        cachedCovers_.clear();
        renderer_.reset();
        if (mfOk) ::MFShutdown();
    }

private:
    void SaveSettings() {
        if (!settingsPath_.empty()) {
            if (auto st = client::SaveClientSettings(settingsPath_, settings_); !st) {
                ORBIT_LOG_WARN("client", "cannot save settings: {}", st.error().Describe());
            }
        }
    }

    void ApplySettings(bool save) {
        SetCurrentLanguage(settings_.language.value_or(DetectSystemLanguage()));
        s_.overlayShortcut = static_cast<int>(settings_.overlayShortcut);
        s_.fullscreenShortcut = static_cast<int>(settings_.fullscreenShortcut);
        const bool dark = settings_.theme == client::ThemeChoice::Dark;
        if (s_.darkTheme.exchange(dark) != dark && s_.hwnd) {
            ::PostMessageW(s_.hwnd, WM_APP_APPLY_THEME, dark ? 1 : 0, 0);
        }
        s_.volumePercent = settings_.volumePercent;
        s_.muted = settings_.muted;
        {
            std::lock_guard lock(s_.audioMutex);
            if (s_.audio) {
                s_.audio->SetVolume(static_cast<float>(settings_.volumePercent) / 100.0f);
                s_.audio->SetMuted(settings_.muted);
            }
        }
        net::ClientPreferencesMsg p = client::StreamPreferences(settings_, model_.recommendation, model_.displayW, model_.displayH);
        model_.requestedFps = p.requestedFps ? p.requestedFps : client::RequestedFps(settings_);
        if (liveBitrateOverrideKbps_ != 0) {  // R7.0 Quick Overlay preset (session only, never saved)
            p.maxBitrateKbps = liveBitrateOverrideKbps_;
            p.requestedBitrateKbps = liveBitrateOverrideKbps_;
        }
        p.softwareDecode = model_.softwareDecode ? 1 : 0;
        p.preferredCodec = static_cast<std::uint8_t>(VideoCodec::H264);
        p.flags |= client::PreferenceFlags(settings_);  // R6.0: UDP-GCM by default; prefer_udp_transport = false forces TCP-TLS
        p.flags |= net::kPrefFlagCodecCaps;  // R7.0 (preferredCodec stays H.264 for pre-R7.0 hosts)
        if (const auto cp = static_cast<std::uint8_t>(settings_.codecPreference); cp != s_.codecPreference.exchange(cp)) {
            s_.codecCapsDirty = true;  // applies from the next game launch
        }
        s_.preferUdp = settings_.preferUdpTransport;
        s_.gamepadEnabled = settings_.gamepadEnabled;
        s_.autoReconnect = settings_.autoReconnect;
        s_.gamepadDeadzone = settings_.gamepadDeadzonePercent;
        {
            std::lock_guard lock(s_.prefsMutex);
            if (p.maxWidth != s_.prefs.maxWidth || p.maxHeight != s_.prefs.maxHeight || p.maxFps != s_.prefs.maxFps ||
                p.maxBitrateKbps != s_.prefs.maxBitrateKbps || p.softwareDecode != s_.prefs.softwareDecode ||
                p.requestedWidth != s_.prefs.requestedWidth || p.requestedHeight != s_.prefs.requestedHeight ||
                p.requestedFps != s_.prefs.requestedFps || p.requestedBitrateKbps != s_.prefs.requestedBitrateKbps ||
                p.flags != s_.prefs.flags) {
                s_.prefs = p;
                s_.prefsDirty = true;
            }
        }
        if (save) SaveSettings();
    }

    void LoadHosts() {
        model_.hosts.clear();
        security::TrustedHosts trusted;
        if (auto p = security::TrustedHosts::DefaultPath()) (void)trusted.Load(*p);
        if (auto hp = AppFile(L"client_history.conf")) history_ = client::LoadClientHistory(*hp);
        for (const auto& h : trusted.List()) {
            client::HostView v;
            v.address = h.address;
            v.port = h.port;
            const bool named = !h.name.empty() && h.name != h.address;
            v.name = named ? Wd(h.name) : IsLoopbackHost(h.address) ? std::wstring(client::L(L"This PC", L"Este PC"))
                     : h.directP2p             ? std::wstring(client::L(L"Direct P2P computer", L"Computador P2P"))
                                               : Wd(h.address);
            if (!named && h.port != 47900) v.name += std::format(L" \u00B7 {} {}", client::L(L"port", L"porta"), h.port);
            v.paired = h.HasCredential();
            v.fingerprintHex = h.fingerprintHex;
            v.direct = h.directP2p;  // R8.1
            v.rendezvousUrl = h.rendezvousUrl;
            v.room = h.rendezvousRoom;
            if (const auto* hh = history_.Find(h.address, h.port)) v.lastConnectedUnix = hh->lastConnectedUnix;
            model_.hosts.push_back(std::move(v));
        }
        std::stable_sort(model_.hosts.begin(), model_.hosts.end(),
                         [](const auto& a, const auto& b) { return a.lastConnectedUnix > b.lastConnectedUnix; });
        RebuildGames();
    }

    void RebuildGames() {
        std::vector<net::GameCatalogEntryMsg> cat;
        std::string addr;
        std::uint16_t port = 0;
        bool connected = false;
        {
            std::lock_guard lock(s_.stateMutex);
            cat = s_.catalog;
            addr = s_.hostAddress;
            port = s_.port;
            connected = s_.phase == ConnPhase::Connected;
        }
        model_.games.clear();
        model_.gamesFromCache = false;
        if (connected) {
            covers_.clear();
            for (const auto& g : cat) {
                if (!g.artworkPng.empty()) {
                    if (auto bmp = renderer_->LoadImageBitmap(g.artworkPng)) covers_[g.id] = bmp;
                }
            }
        } else {
            // Disconnected: the most recent computer's cached catalog (titles + covers), for "continue playing".
            if (model_.hosts.empty()) return;
            addr = model_.hosts.front().address;
            port = model_.hosts.front().port;
            auto dir = CacheDir(addr, port);
            if (!dir) return;
            std::ifstream in(*dir / L"catalog.txt", std::ios::binary);
            std::string line;
            while (std::getline(in, line) && cat.size() < 500) {
                const auto bar = line.find('|');
                if (bar == std::string::npos || bar == 0) continue;
                net::GameCatalogEntryMsg g;
                g.id = line.substr(0, bar);
                g.title = line.substr(bar + 1);
                if (!g.title.empty() && g.title.back() == '\r') g.title.pop_back();
                cat.push_back(std::move(g));
            }
            model_.gamesFromCache = !cat.empty();
            for (const auto& g : cat) {
                if (cachedCovers_.contains(g.id)) continue;
                std::ifstream img(*dir / (Wd(g.id) + L".img"), std::ios::binary);
                std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(img)), std::istreambuf_iterator<char>());
                if (!bytes.empty() && bytes.size() < 8 * 1024 * 1024) {
                    if (auto bmp = renderer_->LoadImageBitmap(bytes)) cachedCovers_[g.id] = bmp;
                }
            }
        }
        const client::HostHistory* hh = history_.Find(addr, port);
        for (const auto& g : cat) {
            client::GameView v;
            v.id = g.id;
            v.title = Wd(g.title);
            auto& map = connected ? covers_ : cachedCovers_;
            if (auto it = map.find(g.id); it != map.end()) v.cover = it->second.Get();
            if (hh) {
                const auto it = std::find(hh->recentGames.begin(), hh->recentGames.end(), g.id);
                if (it != hh->recentGames.end()) v.recentRank = static_cast<int>(it - hh->recentGames.begin());
            }
            model_.games.push_back(std::move(v));
        }
        // When disconnected only recently played games are worth showing from the cache.
        if (!connected) std::erase_if(model_.games, [](const client::GameView& g) { return g.recentRank < 0; });
    }

    void SnapshotModel() {
        {
            std::lock_guard lock(s_.stateMutex);
            model_.phase = s_.phase;
            model_.hostAddress = s_.hostAddress;
            model_.port = s_.port;
            model_.tls = s_.tls;
            model_.connMessage = s_.connMessage;
            model_.connMessageIsError = s_.connError;
            model_.conn = s_.report;
            model_.p2p = s_.p2p;
            model_.reconnectAttempt = s_.reconnectAttempt;
            model_.statusDetail = Wd(s_.statusDetail);
            model_.statusError = s_.statusError;
            model_.streamConfig = s_.streamCfg;
            model_.liveBitrateKbps = s_.streamCfg.currentBitrateKbps ? s_.streamCfg.currentBitrateKbps : s_.streamCfg.bitrateKbps;
            model_.inputReason = Wd(s_.inputReason);
            model_.inputDiag = s_.inputDiag;
        }
        model_.reconnectMax = static_cast<int>(opt_.reconnectAttempts);
        model_.gameState = s_.gameState.load();
        model_.inputEnabled = s_.inputEnabled.load();
        model_.mouseCaptured = s_.mouseCaptured.load();
        model_.inputCaptured = s_.inputCaptured.load();
        model_.inputSent = s_.inputSent.load();
        model_.inputSuppressed = s_.inputSuppressed.load();
        model_.fullscreen = s_.fullscreen.load();
        model_.viewportPxW = renderer_ ? renderer_->Width() : s_.pxW.load();
        model_.viewportPxH = renderer_ ? renderer_->Height() : s_.pxH.load();
        model_.hasVideo = lastFrame_.texture != nullptr;
        model_.hostName = Wd(model_.hostAddress);
        for (auto& h : model_.hosts) {
            h.current = model_.phase != ConnPhase::Idle && h.address == model_.hostAddress && h.port == model_.port;
            if (h.current) model_.hostName = h.name;
        }
        auto& x = model_.metrics;
        x.valid = model_.phase == ConnPhase::Connected && (model_.hasVideo || m_.received.PerSecond() > 0);
        x.inputCaptured = s_.inputCaptured.load();
        x.inputSent = s_.inputSent.load();
        x.inputSuppressed = s_.inputSuppressed.load();
        x.recvFps = m_.received.PerSecond();
        x.decodedFps = m_.decoded.PerSecond();
        x.renderFps = m_.rendered.PerSecond();
        x.mbps = m_.receivedBytes.PerSecond() * 8 / 1e6;
        x.decodeMs = m_.decodeMs.Get().avgMs;
        x.renderMs = m_.renderMs.Get().avgMs;
        x.rttMs = m_.rttUs.load() / 1000.0;
        x.netRttJitterMs = m_.rttJitterUs.load(std::memory_order_relaxed) / 1000.0;
        x.netTransitJitterMs = m_.transitJitterUs.load(std::memory_order_relaxed) / 1000.0;
        x.jitterMs = std::max(x.netRttJitterMs, x.netTransitJitterMs);
        x.appQueueMs = m_.decodeQueueMs.Get().avgMs;
        const auto pacingPct = pacer_.FrameIntervalPercentiles();
        x.pacingP50Ms = pacingPct.p50Ms;
        x.pacingP95Ms = pacingPct.p95Ms;
        x.pacingP99Ms = pacingPct.p99Ms;
        x.pacingJitterMs = pacer_.PacingJitterMs();
        x.captureToPresentMs = m_.captureToPresentMs.Get().avgMs;
        x.droppedFrames = m_.droppedQueue + m_.droppedDecodeError;
        x.keyRequests = m_.keyframeRequests.load() - std::min(m_.keyframeRequests.load(), s_.keyReqBase.load());
        x.decodeErrors = m_.droppedDecodeError;
        x.frameW = lastFrame_.width;
        x.frameH = lastFrame_.height;
        const std::uint32_t targetKbps = model_.streamConfig.targetBitrateKbps
                                             ? model_.streamConfig.targetBitrateKbps
                                             : (model_.streamConfig.bitrateKbps ? model_.streamConfig.bitrateKbps : 15000u);
        const std::uint64_t decErrDelta = x.decodeErrors >= prevDecErrSample_ ? (x.decodeErrors - prevDecErrSample_) : 0;
        prevDecErrSample_ = x.decodeErrors;
        x.estThroughputKbps = net::EstimateAvailableThroughputKbps(x.mbps * 1000.0, targetKbps, x.rttMs, x.jitterMs,
                                                                   0, 0);
        net::PipelineBottleneckSample bs;
        bs.targetFps = model_.streamConfig.fps ? model_.streamConfig.fps : 60u;
        bs.receivedFps = x.recvFps;
        bs.decodedFps = x.decodedFps;
        bs.renderedFps = x.renderFps;
        bs.rttMs = x.rttMs;
        bs.jitterMs = x.jitterMs;
        bs.decodeMs = x.decodeMs;
        bs.renderMs = x.renderMs;
        // The local decode queue is not a Host network send queue.
        bs.decodeErrorsDelta = decErrDelta;
        x.bottleneck = std::string(net::ToString(net::ClassifyPipelineBottleneck(bs)));
        if (x.valid && model_.gameState == net::GameSessionState::Playing) {  // R8.1
            const bool was = model_.decoderBacklog;
            model_.decoderBacklog = backlog_.Update({bs.targetFps, x.decodeMs, x.appQueueMs, x.recvFps, x.decodedFps, m_.droppedQueue + m_.droppedDecodeError}, NowUs());
            if (model_.decoderBacklog != was) {
                ORBIT_LOG_INFO("client", "decoder backlog {}: {} fps, decode {:.2f} ms, queue {:.2f} ms, recv {:.0f} / dec {:.0f} fps, drops {}",
                               model_.decoderBacklog ? "detected" : "cleared", bs.targetFps, x.decodeMs, x.appQueueMs, x.recvFps, x.decodedFps, x.droppedFrames);
            }
        } else {
            backlog_.Reset();
            model_.decoderBacklog = false;
        }
        x.letterboxOrigin = ClassifyLetterboxOrigin(
            ViewportDiagnosticInput{model_.fullscreen, model_.displayW, model_.displayH, model_.viewportPxW, model_.viewportPxH,
                                    model_.streamConfig.sourceWidth, model_.streamConfig.sourceHeight, x.frameW, x.frameH,
                                    settings_.presentationMode});
        {
            std::lock_guard lock(s_.audioMutex);
            if (s_.audio) {
                const auto as = s_.audio->Stats();
                x.audioBufferMs = as.bufferMs;
                x.audioTargetMs = as.targetBufferMs;
                x.audioUnderruns = as.underruns;
                x.audioDrops = as.droppedOverflow;
                x.audioSourceGaps = as.sourceGaps;
                x.audioPrebufferWaits = as.prebufferWaits;
                x.audioDriftAdjustments = as.driftAdjustments;
                x.audioTrimmedMs = as.trimmedMs;
                x.audioMinDepthMs = as.minDepthMs;
            }
        }
        {
            x.transport = std::string(net::ToString(s_.transport.load()));
            x.udpPayloadBudget = s_.directBudget.load();
            if (x.udpPayloadBudget) {  // R8.0 Direct P2P: transport, active MTU budget and NAT type in every display
                x.natType = net::DirectController::NatText(static_cast<net::NatMapping>(s_.directNat.load()), CurrentLanguage() == Language::PortugueseBr);
                x.transport = std::format("Direct-P2P {} · MTU {} B · {}", s_.transport.load() == net::UdpTransportState::UdpActive ? "UDP-GCM" : "UDP-reliable",
                                          x.udpPayloadBudget, x.natType);
            } else {
                x.natType.clear();
            }
            x.udpFallbacks = s_.udpFallbacks.load();
            x.udpRecoveries = s_.udpRecoveries.load();
            x.udpLastFallback = std::string(net::ToString(s_.lastUdpFallback.load()));
            std::lock_guard lock(s_.udpStatsMutex);
            const auto& u = s_.udpStats;
            x.udpLostDatagrams = u.lostDatagrams;
            const double tot = static_cast<double>(u.datagramsReceived + u.lostDatagrams);
            x.udpLossPct = tot > 0 ? 100.0 * static_cast<double>(u.lostDatagrams) / tot : 0.0;
            x.udpIncompleteFrames = u.framesIncomplete;
            x.udpBrokenChainDrops = u.framesDroppedBrokenChain;
            x.udpReplayRejects = u.replayRejects;
            x.udpAuthFailures = u.authFailures;
            x.udpIncExpired = u.incompleteExpired;
            x.udpIncReorder = u.incompleteReorderTimeout;
            x.udpIncSuperseded = u.incompleteSuperseded;
            x.udpIncEvicted = u.incompleteEvicted;
            x.udpMissingFrags = u.missingFragmentsAtDrop;
            x.udpKeyRequests = u.keyframeRequests;
            x.udpFramesDelivered = u.framesDelivered;
            x.udpFecRecovered = u.fecRecovered;
            x.udpFecRejected = u.fecRejected;
            x.udpParityReceived = u.parityReceived;
            x.udpNackRequested = u.nackRequestedFragments;
            x.udpNackRecovered = u.nackRecoveredFragments;
            x.udpNackFrames = u.nackRecoveredFrames;
        }
        {
            std::lock_guard lock(s_.sysMutex);
            x.cpuPercent = s_.sys.process.cpuPercent;
            x.workingSetMiB = s_.sys.process.workingSetBytes / 1048576.0;
            x.gpuDecodePercent = s_.sys.gpu.videoDecode;
        }
        if (x.valid) {  // R5.4.1: keep the last live numbers for the report after disconnect
            model_.lastSessionMetrics = x;
            model_.lastSessionConfig = model_.streamConfig;
        }
        const auto page = shell_.CurrentPage();
        s_.wantSystemSamples = x.valid || page == client::Page::Diagnostics;
        // R6.0 controllers: the session's gamepad thread counts; the Diagnostics page also polls XInput (loaded at
        // run time, no import library) so controllers show up before connecting.
        auto& gv = model_.gamepad;
        gv.enabled = settings_.gamepadEnabled;
        gv.xinputAvailable = s_.gamepadXInput.load();
        gv.detected = s_.gamepadsDetected.load();
        gv.forwarded = s_.gamepadsForwarded.load();
        gv.sent = s_.gamepadSent.load();
        gv.neutralized = s_.gamepadNeutralized.load();
        {
            std::lock_guard lock(s_.stateMutex);
            gv.host = s_.hostGamepad;
        }
        if (page == client::Page::Diagnostics) {
            static input::GamepadReader diagPads;
            const int polled = static_cast<int>(std::ranges::count_if(diagPads.Poll(NowUs()), [](const input::PadSample& p) { return p.connected; }));
            gv.xinputAvailable = gv.xinputAvailable || diagPads.Available();
            gv.detected = std::max(polled, gv.detected);
        }
    }

    void Present(std::span<const ui::InputEvent> events, bool newFrame) {
        SnapshotModel();
        renderer_->SetTearing(client::WantTearing(model_.fullscreen, settings_.lowLatencyPacing));  // R8.1
        model_.tearingActive = renderer_->TearingActive();
        if (!updater_) {  // R9.0
            wchar_t exe[1024]{};
            ::GetModuleFileNameW(nullptr, exe, 1024);
            updater_ = std::make_unique<update::AutoUpdater>(std::string(kBuildLabel), platform::AppDataDirectory().value_or(std::filesystem::path{}) / L"updates", exe);
            updater_->onChange = [this] { s_.Wake(); };
            updater_->SetFeed(settings_.updateFeed);
            updater_->TakeLastResult();
            if (const auto v = updater_->View(); !v.lastResult.empty()) shell_.Toast(update::StatusText(v), !v.lastResult.starts_with("ok"), NowUs());
            if (settings_.updateCheckOnStart && updater_->View().configured) updater_->Check();
        }
        model_.update = updater_->View();
        model_.streamVolume = settings_.volumePercent;
        model_.streamMuted = settings_.muted;
        if (model_.update.state == update::UpdateState::Available && !updateAnnounced_) {
            updateAnnounced_ = true;
            shell_.Toast(update::StatusText(model_.update) + client::L(L" — see Settings", L" — veja Configurações"), false, NowUs());
        }
        const float scale = DipScale(s_);
        const ui::Size viewport{static_cast<float>(renderer_->Width()) / scale, static_cast<float>(renderer_->Height()) / scale};
        const auto palette = ui::MakePalette(settings_.theme == client::ThemeChoice::Light ? ui::ThemeMode::Light : ui::ThemeMode::Dark,
                                             static_cast<ui::Accent>(std::clamp(settings_.accent, 0, 3)));
        const bool onStream = shell_.CurrentPage() == client::Page::Stream;
        const bool showVideo = onStream && lastFrame_.texture;
        client::ShellActions actions;
        const ui::Color bg = onStream ? palette.videoBg : palette.bg;
        const float clear[3] = {bg.r, bg.g, bg.b};
        auto t = renderer_->Compose(showVideo ? lastFrame_.texture.Get() : nullptr, lastFrame_.subresource, lastFrame_.width,
                                    lastFrame_.height, clear, 96.0f * scale, [&](ID2D1DeviceContext* dc) {
                                        canvas_.Begin(dc);
                                        ui_.BeginFrame({viewport, palette, NowUs(), settings_.reducedMotion}, events);
                                        shell_.Draw(ui_, model_, actions);
                                        ui_.EndFrame();
                                        ui::TraceFrame(ui_, scale);
                                        canvas_.End();
                                    }, settings_.presentationMode, model_.streamConfig.sourceWidth, model_.streamConfig.sourceHeight);
        if (!t) {
            ORBIT_LOG_WARN("client", "present: {}", t.error().Describe());
        } else if (newFrame && showVideo) {
            const std::int64_t presentedUs = NowUs();
            pacer_.OnPresented(presentedUs);
            m_.rendered.Add();
            ++m_.framesRendered;
            m_.renderMs.AddUs(t->blitUs + t->presentUs);
            m_.captureToPresentMs.AddUs(presentedUs - lastCaptureUs_);
            if (opt_.latencyProbe) {
                net::StreamConfigMsg sc;
                {
                    std::lock_guard lock(s_.stateMutex);
                    sc = s_.streamCfg;
                }
                auto low = barcode_.Read(d3d_.device.Get(), d3d_.context.Get(), lastFrame_.texture.Get(), lastFrame_.subresource,
                                         lastFrame_.width, lastFrame_.height, sc.sourceWidth, sc.sourceHeight);
                if (low) {
                    const std::int64_t patternUs = diagnostics::LatencyBarcode::Expand(*low, presentedUs);
                    const std::int64_t toPresent = presentedUs - patternUs;
                    if (toPresent >= 0 && toPresent < 5'000'000) {
                        m_.patternToPresentMs.AddUs(toPresent);
                        m_.patternToCaptureMs.AddUs(lastCaptureUs_ - patternUs);
                        ++m_.probesOk;
                    } else {
                        ++m_.probesFailed;
                    }
                } else {
                    ++m_.probesFailed;
                }
            }
        }
        const bool streamMode = shell_.StreamInputMode(model_);
        if (s_.streamInputMode.exchange(streamMode) != streamMode && !streamMode && s_.mouseCaptured) {
            ::PostMessageW(s_.hwnd, WM_APP_SET_CAPTURE, 0, 0);
        }
        s_.a11y->Publish(ui_.Elements(), scale, ui_.FocusedId());
        HandleActions(actions);
    }

    void HandleActions(const client::ShellActions& a) {
        bool again = false;
        if (a.quickBitrateKbps) {
            liveBitrateOverrideKbps_ = *a.quickBitrateKbps;
            ORBIT_LOG_INFO("client", "quick overlay: live bitrate -> {} kbps", liveBitrateOverrideKbps_);
            ApplySettings(false);  // sends ClientPreferences; the Host reconfigures NVENC live
        }
        if (a.connect) liveBitrateOverrideKbps_ = 0;
        if (a.connect) {
            s_.userCancelled = false;  // R8.1: a previous Disconnect must not cancel this Direct-P2P attempt
            {
                std::lock_guard lock(s_.reqMutex);
                s_.pendingConnect = *a.connect;
            }
            s_.reqCv.notify_one();
            {
                std::lock_guard lock(s_.stateMutex);
                s_.phase = ConnPhase::Connecting;  // immediate feedback; the connection thread confirms
                s_.connMessage.clear();
                s_.connError = false;
                if (auto inv = security::ParseInvitation(a.connect->host)) {
                    s_.hostAddress = inv->address;
                    s_.port = inv->port;
                } else {
                    s_.hostAddress = a.connect->host;
                    s_.port = static_cast<std::uint16_t>(std::atoi(a.connect->port.c_str()));
                }
                s_.report = {};  // the connection thread fills it step by step (no stale result from a previous attempt)
                s_.report.address = s_.hostAddress;
                s_.report.port = s_.port;
                s_.report.test = a.connect->testOnly;
            }
            again = true;
        }
        if (a.disconnect) {
            s_.userCancelled = true;
            {
                std::lock_guard lock(s_.stateMutex);
                s_.resumeGameId.clear();  // R7.0: never resume after the user left
            }
            std::lock_guard lock(s_.stopMutex);
            if (s_.activeConnStop) s_.activeConnStop->request_stop();
        }
        if (a.closeGameAndDisconnect) {
            // R5.2: explicit authenticated command to gracefully close the authorized game on Host and disconnect.
            // Host validates remote-input lock/policy and targets only the active session's game process.
            {
                std::lock_guard lock(s_.stateMutex);
                s_.resumeGameId.clear();
            }
            s_.userCancelled = true;
            SendOnChannel(s_, net::MessageType::StopGameRequest, net::EncodeU8(net::kStopGameAndDisconnect));
        }
        if (a.launchGame) {
            {
                std::lock_guard lock(s_.stateMutex);
                s_.lastLaunchGameId = *a.launchGame;  // R7.0: resumed after an unexpected drop
            }
            SendOnChannel(s_, net::MessageType::LaunchGameRequest, net::Encode(net::LaunchGameRequestMsg{*a.launchGame}));
            history_.MarkPlayed(model_.hostAddress, model_.port, *a.launchGame);
            if (auto hp = AppFile(L"client_history.conf")) (void)client::SaveClientHistory(*hp, history_);
            RebuildGames();
            again = true;
        }
        if (a.stopGame) SendOnChannel(s_, net::MessageType::StopGameRequest, net::EncodeU8(0));
        if (a.forgetHost) {
            security::TrustedHosts trusted;
            if (auto p = security::TrustedHosts::DefaultPath()) {
                (void)trusted.Load(*p);
                if (trusted.Remove(a.forgetHost->first, a.forgetHost->second)) (void)trusted.Save(*p);
            }
            history_.Forget(a.forgetHost->first, a.forgetHost->second);
            if (auto hp = AppFile(L"client_history.conf")) (void)client::SaveClientHistory(*hp, history_);
            if (auto dir = CacheDir(a.forgetHost->first, a.forgetHost->second)) {
                std::error_code ec;
                std::filesystem::remove_all(*dir, ec);  // only this host's cached titles/covers
            }
            ORBIT_LOG_INFO("client", "forgot host {}:{}", a.forgetHost->first, a.forgetHost->second);
            s_.hostsRev.fetch_add(1);
            again = true;
        }
        if (a.update.check) updater_->Check();
        if (a.update.cancel) updater_->Cancel();
        if (a.update.install) updater_->Install();
        if (!closingForUpdate_ && model_.phase == ConnPhase::Idle && updater_->View().state == update::UpdateState::Ready && updater_->SwapAndRestart()) {
            closingForUpdate_ = true;
            ::PostMessageW(s_.hwnd, WM_CLOSE, 0, 0);
        }
        if (a.requestedFullscreen) ::PostMessageW(s_.hwnd, WM_APP_FULLSCREEN, *a.requestedFullscreen, 0);
        if (a.mouseCapture) ::PostMessageW(s_.hwnd, WM_APP_SET_CAPTURE, *a.mouseCapture ? 1 : 0, 0);
        if (a.settingsChanged) {
            updater_->SetFeed(settings_.updateFeed);
            ApplySettings(true);
            again = true;
        }
        if (a.copyDiagnostics) WriteClipboard(client::ClientShell::BuildDiagnosticsText(model_, settings_.presentationMode));
        if (a.openLogsFolder) {
            if (auto dir = platform::AppDataDirectory()) {
                const auto logs = *dir / L"logs";
                ::ShellExecuteW(nullptr, L"open", logs.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }
        if (again) s_.Wake();
    }

    std::wstring ReadClipboard() {
        std::wstring out;
        // Another program (remote desktop clipboard sync, clipboard history) may hold the clipboard for a moment.
        bool open = false;
        for (int i = 0; i < 20 && !(open = ::OpenClipboard(s_.hwnd) != FALSE); ++i) ::Sleep(10);
        if (!open) return out;
        if (HANDLE h = ::GetClipboardData(CF_UNICODETEXT)) {
            if (const auto* p = static_cast<const wchar_t*>(::GlobalLock(h))) {
                out.assign(p, wcsnlen(p, 4096));
                ::GlobalUnlock(h);
            }
        }
        ::CloseClipboard();
        return out;
    }

    void WriteClipboard(std::wstring_view text) {
        if (!::OpenClipboard(s_.hwnd)) return;
        ::EmptyClipboard();
        if (HGLOBAL g = ::GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t))) {
            auto* p = static_cast<wchar_t*>(::GlobalLock(g));
            std::copy(text.begin(), text.end(), p);
            p[text.size()] = 0;
            ::GlobalUnlock(g);
            if (!::SetClipboardData(CF_UNICODETEXT, g)) ::GlobalFree(g);
        }
        ::CloseClipboard();
    }

    const Options& opt_;
    Shared& s_;
    ClientMeters& m_;
    client::ClientSettings& settings_;
    std::unique_ptr<update::AutoUpdater> updater_;  // R9.0
    bool updateAnnounced_ = false, closingForUpdate_ = false;
    std::filesystem::path settingsPath_;
    client::ClientShell shell_;
    std::uint32_t liveBitrateOverrideKbps_ = 0;  // R7.0 Quick Overlay bitrate preset (UI thread, session only)
    ui::Canvas canvas_;
    ui::Ui ui_;
    client::ShellModel model_;
    client::ClientHistory history_;
    platform::D3D11Context d3d_;
    std::unique_ptr<renderer::D3D11Renderer> renderer_;
    std::unique_ptr<decoder::MfH264Decoder> decoder_;
    VideoCodec failedCodec_ = static_cast<VideoCodec>(0);  // R7.0: don't retry a decoder that failed to open
    decoder::DecodedFrame lastFrame_;
    std::int64_t lastCaptureUs_ = 0;
    std::map<std::string, platform::ComPtr<ID2D1Bitmap>> covers_, cachedCovers_;
    client::BarcodeReader barcode_;
    FramePacer pacer_;
    client::DecodeBacklogDetector backlog_;  // R8.1
    platform::PrecisionSleeper pacerSleeper_;
    std::uint64_t prevDecErrSample_ = 0;
};

void PrintUsage() {
    std::fprintf(stderr,
        "OrbitStreamClient %s - Game-Only Remote Play (R4)\n\n"
        "usage: OrbitStreamClient [options]\n"
        "  --code CODE           pairing code shown by OrbitStreamHost (first pairing only)\n"
        "  --host ADDRESS|INVITE host address, or the orbit:// pairing invitation              [127.0.0.1]\n"
        "  --port P                                                                          [47900]\n"
        "  --tls                 Windows Schannel TLS (default on)\n"
        "  --no-tls              plaintext loopback diagnostic only\n"
        "  --connect             connect at start using the saved device credential (no code)\n"
        "  --fingerprint HEX     pinned host TLS SHA-256 certificate fingerprint (enables --tls)\n"
        "  --game ID             auto-launch authorised game ID after connecting\n"
        "  --name NAME           name shown in the host's consent prompt\n"
        "  --fullscreen          start in borderless fullscreen\n"
        "  --no-overlay          hide the statistics strip (F2 toggles it)\n"
        "  --reconnect N         reconnection attempts after a drop                        [5]\n"
        "  --exit-after S        disconnect after S seconds and print a JSON summary\n"
        "  --latency-probe       read OrbitTestPattern's timestamp barcode\n"
        "  --software-decode     decode H.264 on the CPU for this run (compatibility test)\n"
        "  --config FILE         key = value settings (see config\\client.example.conf)\n"
        "  --lang CODE           UI language: pt-BR or en                                    [auto]\n"
        "  --page NAME           start on home|library|computers|settings|diagnostics\n"
        "  --log-level LEVEL     trace|debug|info|warn|error                                [info]\n",
        kVersionString);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    platform::SetupGuiProcessConsole(false);
    CommandLine cli;
    cli.Option("code").Option("host").Option("port").Option("fingerprint").Option("game").Option("name")
        .Option("reconnect").Option("exit-after").Option("config").Option("lang").Option("log-level").Option("page")
        .Flag("tls").Flag("no-tls").Flag("connect").Flag("fullscreen").Flag("no-overlay").Flag("latency-probe").Flag("software-decode").Flag("help");
    if (auto st = cli.Parse(CommandLine::FromWide(argc, argv)); !st || cli.Has("help")) {
        if (!st) std::fprintf(stderr, "error: %s\n\n", st.error().message.c_str());
        PrintUsage();
        return st ? 0 : 2;
    }
    auto appData = platform::AppDataDirectory();
    log::Level level = log::Level::Info;
    if (auto l = cli.Get("log-level"); l && !log::ParseLevel(*l, level)) {
        std::fprintf(stderr, "error: invalid --log-level\n");
        return 2;
    }
    // R5.4.4: never block every logging thread on a console in QuickEdit / selection mode or a full pipe.
    log::Configure(level, appData ? *appData / L"logs" / L"client.log" : std::filesystem::path{},
                   ::GetFileType(::GetStdHandle(STD_ERROR_HANDLE)) == FILE_TYPE_DISK);
    ORBIT_LOG_INFO("startup", "{} client pid={}", kBuildLabel, ::GetCurrentProcessId());

    Options opt;
    if (auto file = cli.Get("config")) {
        auto kv = LoadKeyValueFile(platform::Utf8ToWide(*file));
        if (!kv) { std::fprintf(stderr, "error: %s\n", kv.error().Describe().c_str()); return 2; }
        for (const auto& [k, v] : *kv) {
            if (auto st = ApplyClientSetting(opt.config, k, v); !st) {
                std::fprintf(stderr, "error in %s: %s\n", file->c_str(), st.error().message.c_str());
                return 2;
            }
        }
    }
    for (const auto& [k, v] : cli.Values()) {
        if (k == "host") {
            if (auto inv = security::ParseInvitation(v)) {
                opt.config.hostAddress = inv->address;
                opt.config.port = inv->port;
                opt.config.expectedCertFingerprint = inv->fingerprintHex;
                opt.config.useTls = true;
                continue;
            }
        }
        if (k == "host" || k == "port" || k == "fingerprint" || k == "lang") {
            if (auto st = ApplyClientSetting(opt.config, k, v); !st) {
                std::fprintf(stderr, "error: --%s: %s\n", k.c_str(), st.error().message.c_str());
                return 2;
            }
        } else if (k == "code") {
            opt.code = v;
        } else if (k == "page") {
            static const std::pair<const char*, client::Page> kPages[] = {
                {"home", client::Page::Home}, {"library", client::Page::Library}, {"computers", client::Page::Computers},
                {"settings", client::Page::Settings}, {"diagnostics", client::Page::Diagnostics}};
            for (const auto& [name, page] : kPages) {
                if (v == name) opt.startPage = page;
            }
            if (!opt.startPage) { std::fprintf(stderr, "error: --page must be home, library, computers, settings or diagnostics\n"); return 2; }
        } else if (k == "game") {
            opt.autoGameId = v;
        } else if (k == "name") {
            if (v.empty() || v.size() > 64) { std::fprintf(stderr, "error: --name must be 1..64 characters\n"); return 2; }
            opt.clientName = v;
        } else if (k == "reconnect") {
            auto n = ParseUInt(v, 0, 100);
            if (!n) { std::fprintf(stderr, "error: --reconnect: %s\n", n.error().message.c_str()); return 2; }
            opt.reconnectAttempts = *n;
        } else if (k == "exit-after") {
            auto n = ParseUInt(v, 1, 86'400);
            if (!n) { std::fprintf(stderr, "error: --exit-after: %s\n", n.error().message.c_str()); return 2; }
            opt.exitAfterSeconds = *n;
        }
    }
    if (cli.Has("tls") || !opt.config.expectedCertFingerprint.empty()) opt.config.useTls = true;
    if (cli.Has("no-tls")) opt.config.useTls = false;
    opt.autoConnect = cli.Has("connect");
    if (cli.Has("fullscreen")) opt.config.startFullscreen = true;
    opt.latencyProbe = cli.Has("latency-probe");
    for (char& c : opt.clientName) {
        if (c < 0x20 || c > 0x7E) c = '?';
    }
    if (auto st = opt.config.Validate(); !st) {
        std::fprintf(stderr, "error: %s\n", st.error().Describe().c_str());
        return 2;
    }
    if (!opt.code.empty()) {
        if (auto parsed = security::SessionCode::Parse(opt.code); !parsed) {
            std::fprintf(stderr, "error: invalid session code: %s\n", parsed.error().message.c_str());
            return 2;
        }
    }

    // Persistent preferences (command-line language / overlay flags win for this run only).
    const auto settingsPath = AppFile(L"client_settings.conf").value_or(std::filesystem::path{});
    client::ClientSettings settings = settingsPath.empty() ? client::ClientSettings{} : client::LoadClientSettings(settingsPath);
    if (opt.config.language) settings.language = *opt.config.language;
    if (cli.Has("no-overlay")) settings.showStatsOverlay = false;
    if (cli.Has("software-decode")) settings.decoder = client::DecoderChoice::Software;  // this run only
    SetCurrentLanguage(settings.language.value_or(DetectSystemLanguage()));

    net::WinsockScope wsa;
    if (!wsa.Ok()) { std::fprintf(stderr, "error: Winsock initialisation failed\n"); return 1; }

    Shared shared;
    std::stop_source stop;
    const HINSTANCE inst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = static_cast<HICON>(::LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED));
    wc.hIconSm = static_cast<HICON>(::LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, ::GetSystemMetrics(SM_CXSMICON),
                                                 ::GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    if (!wc.hIcon) wc.hIcon = ::LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"OrbitStreamClientWindow";
    ::RegisterClassExW(&wc);

    const UINT sysDpi = ::GetDpiForSystem();
    RECT work{};
    ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int maxW = work.right - work.left, maxH = work.bottom - work.top;
    int w = std::min(MulDiv(1280, sysDpi, 96), maxW), h = std::min(MulDiv(800, sysDpi, 96), maxH);
    RECT r{0, 0, w, h};
    ::AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, sysDpi);
    w = std::min<int>(r.right - r.left, maxW);
    h = std::min<int>(r.bottom - r.top, maxH);
    shared.hwnd = ::CreateWindowExW(0, wc.lpszClassName, L"OrbitStream Client", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, w, h,
                                    nullptr, nullptr, inst, &shared);
    if (!shared.hwnd) { std::fprintf(stderr, "error: cannot create window\n"); return 1; }
    shared.darkTheme = settings.theme == client::ThemeChoice::Dark;
    (void)platform::ApplyNativeWindowTheme(shared.hwnd, shared.darkTheme.load());
    shared.dpi = ::GetDpiForWindow(shared.hwnd);
    RECT cr{};
    ::GetClientRect(shared.hwnd, &cr);
    shared.pxW = std::max<LONG>(cr.right, 1);
    shared.pxH = std::max<LONG>(cr.bottom, 1);
    shared.a11y = std::make_unique<ui::AccessibleTree>(shared.hwnd);
    ::ShowWindow(shared.hwnd, SW_SHOWDEFAULT);  // honours the shortcut's "Run: minimized/maximized"
    if (opt.config.startFullscreen) ToggleFullscreen(shared);

    ClientMeters meters;
    RunSummary summary;
    std::jthread sampler([&](std::stop_token st) {
        platform::SetCurrentThreadName(L"orbit-stats");
        platform::ProcessMetrics proc;
        std::optional<diagnostics::GpuUsageSampler> gpu;
        while (!st.stop_requested()) {
            // Sampling (PDH GPU counters especially) costs CPU: only while a stream runs or
            // the Diagnostics page is open.
            if (shared.wantSystemSamples.load()) {
                if (!gpu) gpu.emplace();
                SystemSample s{proc.Sample(), gpu->Sample()};
                std::lock_guard lock(shared.sysMutex);
                shared.sys = s;
            }
            for (int i = 0; i < 10 && !st.stop_requested(); ++i) std::this_thread::sleep_for(100ms);
        }
    });

    Presenter presenter(opt, shared, meters, settings, settingsPath);
    std::jthread render([&](std::stop_token) { presenter.Run(stop.get_token()); });
    Connection connection(opt, shared, meters);
    std::jthread conn([&](std::stop_token) {
        connection.Run(stop.get_token(), summary);
        if (opt.exitAfterSeconds) ::PostMessageW(shared.hwnd, WM_APP_VIDEO_DONE, 0, 0);
    });

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    stop.request_stop();
    shared.userCancelled = true;
    {
        std::lock_guard lock(shared.stopMutex);
        if (shared.activeConnStop) shared.activeConnStop->request_stop();
    }
    shared.reqCv.notify_all();
    shared.Wake();
    conn.join();
    render.join();
    sampler.request_stop();
    sampler.join();
    {
        std::lock_guard lock(shared.audioMutex);
        shared.audio.reset();
    }

    JsonWriter j;
    j.BeginObject();
    j.Field("framesRendered", summary.framesRendered).Field("framesDropped", summary.dropped);
    j.Field("framesDecoded", summary.framesDecoded).Field("discardedAwaitingKeyframe", summary.discardedAwaitKey);
    j.Field("keyframeRequests", summary.keyframeRequests).Field("decodeErrors", summary.decodeErrors);
    j.Field("receivedFpsMean", Mean(summary.recvFps)).Field("renderedFpsMean", Mean(summary.renderFps));
    j.Field("receivedKbpsMean", Mean(summary.kbps));
    j.Field("decodeMsMean", Mean(summary.decodeMs)).Field("renderMsMean", Mean(summary.renderMs));
    j.Field("sendToReceiveMsMean", Mean(summary.transitMs));
    j.Field("captureToPresentMsMean", Mean(summary.capToPresentMs)).Field("captureToPresentMsMax", Max(summary.capToPresentMax));
    j.Field("clientCpuPercentMean", Mean(summary.cpu)).Field("gpuVideoDecodePercentMean", Mean(summary.gpuDec));
    if (opt.latencyProbe) {
        j.Field("probesOk", summary.probesOk).Field("probesFailed", summary.probesFailed);
        j.Field("patternToCaptureMsMean", Mean(summary.patternToCapture));
        j.Field("patternToPresentMsMean", Mean(summary.patternToPresent)).Field("patternToPresentMsMax", Max(summary.patternToPresentMax));
    }
    j.Field("error", summary.error);
    j.EndObject();
    std::printf("%s\n", j.Str().c_str());
    log::Shutdown();
    return summary.error.empty() ? 0 : 1;
}
