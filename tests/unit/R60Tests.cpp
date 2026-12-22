// R6.0: UDP-GCM default transport (Stage 1), virtual Xbox 360 controller (Stage 2), diagnostics and version (Stage 3).
#include "LoopbackHarness.h"

#include <d2d1_1.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "client/ClientSettings.h"
#include "client/ClientShell.h"
#include "core/Version.h"
#include "core/Locale.h"
#include "host/HostShell.h"
#include "input/GamepadReader.h"
#include "input/VirtualGamepad.h"
#include "ui/Canvas.h"
#include "ui/Theme.h"
#include "ui/Ui.h"

namespace orbit {

using namespace std::chrono_literals;
using namespace orbit::testing;

namespace {

// Software Direct2D target backed by a WIC bitmap: text layout and trimming run exactly as on screen.
struct R60Offscreen {
    Microsoft::WRL::ComPtr<IWICBitmap> bmp;
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> dc;
    bool Init(int w, int h) {
        (void)::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
        if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
        if (FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return false;
        Microsoft::WRL::ComPtr<ID2D1Factory1> f;
        if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, f.GetAddressOf()))) return false;
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        if (FAILED(f->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return false;
        return SUCCEEDED(rt.As(&dc));
    }
};

// Renders the pt-BR Settings page at w x h and returns the texts the canvas had to cut.
std::vector<std::wstring> TruncatedSettingsTexts(int w, int h, std::vector<std::wstring>* onScreen = nullptr) {
    R60Offscreen target;
    if (!target.Init(w, h)) return {L"<no render target>"};
    ui::Canvas canvas;
    const ui::Palette pal = ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Teal);
    client::ClientSettings settings;
    client::ClientShell shell(settings);
    shell.Navigate(client::Page::Settings);
    ui::Ui ui(canvas);
    const client::ShellModel model;
    // Union over the whole page: the first frames at the top, then scrolled step by step to the end (R6.0 rows sit
    // in the last section).
    std::vector<std::wstring> cut;
    for (int frame = 0; frame < 14; ++frame) {
        std::vector<ui::InputEvent> ev;
        if (frame >= 2) {
            ui::InputEvent wheel;
            wheel.type = ui::InputEvent::Type::Wheel;
            wheel.x = static_cast<float>(w) / 2;
            wheel.y = static_cast<float>(h) / 2;
            wheel.wheel = -3;
            ev.push_back(wheel);
        }
        client::ShellActions out;
        target.dc->BeginDraw();
        canvas.Begin(target.dc.Get());
        ui.BeginFrame({{static_cast<float>(w), static_cast<float>(h)}, pal, 1'000'000LL + frame * 100'000LL, true}, ev);
        shell.Draw(ui, model, out);
        ui.EndFrame();
        for (const auto& tt : canvas.Truncated()) {
            if (std::find(cut.begin(), cut.end(), tt.full) == cut.end()) cut.push_back(tt.full);
        }
        if (onScreen) {
            for (const auto& e : ui.Elements()) {
                if (e.visible.w > 0 && e.visible.h > 0) onScreen->push_back(e.name);
            }
        }
        canvas.End();
        (void)target.dc->EndDraw();
    }
    return cut;
}

}  // namespace

// ---- Stage 1: UDP-GCM default ------------------------------------------------------------------------------

TEST(R60UdpDefault, NewClientSettingsPreferUdpGcm) {
    const client::ClientSettings fresh;
    EXPECT_TRUE(fresh.preferUdpTransport);
    EXPECT_TRUE(client::ParseSettings("").preferUdpTransport);                    // no settings file yet
    EXPECT_TRUE(client::ParseSettings("prefer_udp_transport = maybe\n").preferUdpTransport);  // invalid -> default
    const std::uint8_t flags = client::PreferenceFlags(fresh);
    EXPECT_EQ(flags & net::kPrefFlagUdpMedia, net::kPrefFlagUdpMedia);
    EXPECT_EQ(flags & net::kPrefFlagUdpV2, net::kPrefFlagUdpV2);  // FEC/NACK extensions stay on with the default
    const std::string text = client::SerializeSettings(fresh);
    EXPECT_NE(text.find("prefer_udp_transport = true"), std::string::npos);
    EXPECT_EQ(client::ParseSettings(text), fresh);
}

TEST(R60UdpDefault, ExplicitFalseKeepsTcpTlsAndIsPersisted) {
    const auto s = client::ParseSettings("prefer_udp_transport = false\n");
    EXPECT_FALSE(s.preferUdpTransport);
    const std::uint8_t flags = client::PreferenceFlags(s);
    EXPECT_EQ(flags & (net::kPrefFlagUdpMedia | net::kPrefFlagUdpV2), 0);
    EXPECT_NE(client::SerializeSettings(s).find("prefer_udp_transport = false"), std::string::npos);
    EXPECT_FALSE(client::ParseSettings(client::SerializeSettings(s)).preferUdpTransport);
}

// Loopback: a Client with prefer_udp_transport = false never gets a UDP offer and streams over TCP-TLS.
TEST(R60UdpDefault, ExplicitFalseForcesTcpTlsOnLoopback) {
    DataDirSandbox sandbox("r60-tcp");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47960);
    h.closeDelay = 50ms;
    ASSERT_TRUE(h.server->Start().has_value());
    Peer c;
    ASSERT_TRUE(c.Connect(h, "r60-tcp"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 3000));
    ASSERT_TRUE(c.SendPrefs(client::PreferenceFlags(client::ParseSettings("prefer_udp_transport = false\n"))));
    ASSERT_TRUE(c.Launch());
    EXPECT_TRUE(WaitFor([&] { return c.tcpVideo.load() >= 20; }, 5000)) << "tcp video=" << c.tcpVideo.load();
    EXPECT_EQ(c.udpOffers.load(), 0);
    EXPECT_NE(h.server->Stats().transport, net::UdpTransportState::UdpActive);
    c.Close(true);
    EXPECT_TRUE(BackToListening(h));
}

// Loopback: the default settings negotiate UDP-GCM (offer, probe, activation) and deliver video over UDP.
TEST(R60UdpDefault, DefaultSettingsNegotiateUdpGcmOnLoopback) {
    DataDirSandbox sandbox("r60-udp");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    const std::uint8_t udpBits = client::PreferenceFlags(client::ClientSettings{}) & (net::kPrefFlagUdpMedia | net::kPrefFlagUdpV2);
    ASSERT_EQ(udpBits, net::kPrefFlagUdpMedia | net::kPrefFlagUdpV2);
    CoordHost h(47961);
    h.closeDelay = 50ms;
    ASSERT_TRUE(h.server->Start().has_value());
    Peer c;
    StartStreaming(h, c, "r60-udp");
    if (HasFatalFailure()) return;
    EXPECT_EQ(h.server->Stats().transport, net::UdpTransportState::UdpActive);
    EXPECT_GE(c.udpOffers.load(), 1);
    c.Close(true);
    EXPECT_TRUE(BackToListening(h));
}

// The UDP toggle no longer says "(experimental)" and its label and hint fit at 1280x800 and 1920x1080.
TEST(R60UdpDefault, SettingsLabelFitsWithoutClipping) {
    const Language prev = CurrentLanguage();
    SetCurrentLanguage(Language::PortugueseBr);
    for (auto [w, h] : {std::pair{1280, 800}, std::pair{1920, 1080}}) {
        std::vector<std::wstring> onScreen;
        const auto cut = TruncatedSettingsTexts(w, h, &onScreen);
        // The scroll reached the R6.0 rows (UDP toggle and the controller toggle at the end of the page).
        EXPECT_NE(std::find(onScreen.begin(), onScreen.end(), L"Suporte a controle (XInput)"), onScreen.end()) << w << "x" << h;
        EXPECT_NE(std::find(onScreen.begin(), onScreen.end(), L"Mídia UDP criptografada (recomendado)"), onScreen.end()) << w << "x" << h;
        for (const auto& s : cut) {
            EXPECT_EQ(s.find(L"experimental"), std::wstring::npos);
            EXPECT_NE(s, L"Mídia UDP criptografada (recomendado)") << w << "x" << h;
            EXPECT_NE(s, L"AES-256-GCM; volta automaticamente para TCP-TLS se bloqueado") << w << "x" << h;
            EXPECT_NE(s, L"Suporte a controle (XInput)") << w << "x" << h;  // R6.0 Stage 2 toggle
            EXPECT_NE(s, L"Controles Xbox/XInput; o Host precisa do ViGEmBus") << w << "x" << h;
        }
    }
    SetCurrentLanguage(prev);
}

}  // namespace orbit

// ---- Stage 2: virtual Xbox 360 controller ------------------------------------------------------------------

namespace orbit {
namespace {

net::GamepadStateV2Msg Pad(std::uint8_t slot, std::uint32_t seq, std::uint16_t buttons = 0, std::uint8_t lt = 0,
                           std::int16_t lx = 0, bool connected = true) {
    net::GamepadStateV2Msg m;
    m.slot = slot;
    m.connected = connected;
    m.buttons = buttons;
    m.leftTrigger = lt;
    m.thumbLX = lx;
    m.seq = seq;
    return m;
}

// Fake XInput for GamepadReader (plain function pointers, so global state).
std::atomic<int> g_fakeConnectedMask{0};
std::atomic<int> g_fakeGetCalls[4];
std::atomic<int> g_fakeSetCalls{0};
std::atomic<std::uint32_t> g_fakeLastVibration{0};
DWORD WINAPI FakeGetState(DWORD i, XINPUT_STATE* st) {
    ++g_fakeGetCalls[i];
    if (!((g_fakeConnectedMask.load() >> i) & 1)) return ERROR_DEVICE_NOT_CONNECTED;
    *st = {};
    st->Gamepad.wButtons = static_cast<WORD>(XINPUT_GAMEPAD_A | 0x0400);  // 0x0400 is not an XInput button
    st->Gamepad.bRightTrigger = 77;
    st->Gamepad.sThumbRY = -20000;
    return ERROR_SUCCESS;
}
DWORD WINAPI FakeSetState(DWORD, XINPUT_VIBRATION* v) {
    ++g_fakeSetCalls;
    g_fakeLastVibration = (static_cast<std::uint32_t>(v->wLeftMotorSpeed) << 16) | v->wRightMotorSpeed;
    return ERROR_SUCCESS;
}

}  // namespace

TEST(R60GamepadProtocol, V2RoundTripLegacyPayloadAndStrictValidation) {
    net::GamepadStateV2Msg m = Pad(3, 0xDEADBEEF, 0xF3FF, 255, -32768);
    m.rightTrigger = 1;
    m.thumbLY = 32767;
    m.thumbRX = -1;
    m.thumbRY = 123;
    auto bytes = net::Encode(m);
    ASSERT_EQ(bytes.size(), net::kGamepadStateV2Size);
    auto back = net::DecodeGamepadStateAny(bytes);
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(*back, m);

    // Legacy R2 payload (20 bytes): slot 0, connected, unused button bits cleared.
    auto legacy = net::DecodeGamepadStateAny(net::Encode(net::GamepadStateMsg{0xFFFF, 10, 20, -5, 6, -7, 8}));
    ASSERT_TRUE(legacy.has_value());
    EXPECT_EQ(legacy->slot, 0);
    EXPECT_TRUE(legacy->connected);
    EXPECT_EQ(legacy->buttons, net::kGamepadValidButtons);
    EXPECT_EQ(legacy->thumbRY, 8);

    auto bad = bytes;
    bad[1] = 4;  // slot >= 4
    EXPECT_FALSE(net::DecodeGamepadStateAny(bad).has_value());
    bad = bytes;
    bad[0] = 2;  // unknown version
    EXPECT_FALSE(net::DecodeGamepadStateAny(bad).has_value());
    bad = bytes;
    bad[2] = 0x80;  // reserved flag bit
    EXPECT_FALSE(net::DecodeGamepadStateAny(bad).has_value());
    for (std::size_t n : {0u, 1u, 18u, 21u, 64u}) {
        std::vector<std::uint8_t> sized(n, 1);
        EXPECT_FALSE(net::DecodeGamepadStateAny(sized).has_value()) << n;
    }
    bad = bytes;
    bad[3] = 0xFF;  // buttons low byte, high byte keeps 0xF3: sanitised to valid XInput bits
    bad[4] = 0xFF;
    auto sanitized = net::DecodeGamepadStateAny(bad);
    ASSERT_TRUE(sanitized.has_value());
    EXPECT_EQ(sanitized->buttons, net::kGamepadValidButtons);

    auto rumble = net::DecodeGamepadRumble(net::Encode(net::GamepadRumbleMsg{2, 200, 30}));
    ASSERT_TRUE(rumble.has_value());
    EXPECT_EQ(*rumble, (net::GamepadRumbleMsg{2, 200, 30}));
    EXPECT_FALSE(net::DecodeGamepadRumble(net::Encode(net::GamepadRumbleMsg{4, 1, 1})).has_value());
    EXPECT_FALSE(net::DecodeGamepadRumble(std::vector<std::uint8_t>{0, 1}).has_value());

    net::GamepadHostStatusMsg hs{net::GamepadBackendState::Ready, 0b0101, 10, 8, 2, 0};
    auto hsBack = net::DecodeGamepadHostStatus(net::Encode(hs));
    ASSERT_TRUE(hsBack.has_value());
    EXPECT_EQ(*hsBack, hs);
    hs.connectedSlots = 0x10;
    EXPECT_FALSE(net::DecodeGamepadHostStatus(net::Encode(hs)).has_value());

    EXPECT_TRUE(net::IsKnownType(static_cast<std::uint8_t>(net::MessageType::GamepadRumble)));
    EXPECT_TRUE(net::IsKnownType(static_cast<std::uint8_t>(net::MessageType::GamepadHostStatus)));
    EXPECT_FALSE(net::IsKnownType(69));  // R7.0 took 68 (CodecCaps)
    EXPECT_EQ(client::PreferenceFlags(client::ClientSettings{}) & net::kPrefFlagGamepad, net::kPrefFlagGamepad);
    EXPECT_EQ(client::PreferenceFlags(client::ParseSettings("gamepad_enabled = false\n")) & net::kPrefFlagGamepad, 0);
    EXPECT_EQ(client::ParseSettings("gamepad_deadzone_percent = 80\n").gamepadDeadzonePercent, 0);  // out of range -> default
    EXPECT_EQ(client::ParseSettings("gamepad_deadzone_percent = 12\n").gamepadDeadzonePercent, 12);
}

TEST(R60GamepadManager, GatesNeutralizeRateLimitStaleRumbleAndUnplug) {
    auto backend = std::make_unique<input::MockVirtualGamepadBackend>(true);
    auto* mock = backend.get();
    input::VirtualGamepadManager mgr(std::move(backend));
    std::vector<net::GamepadRumbleMsg> rumbles;
    std::mutex rmu;
    mgr.SetRumbleHandler([&](const net::GamepadRumbleMsg& r) {
        std::lock_guard lock(rmu);
        rumbles.push_back(r);
    });
    using R = input::VirtualGamepadManager::Result;
    std::int64_t t = 1'000'000;
    EXPECT_EQ(mgr.Apply(Pad(0, 1, XINPUT_GAMEPAD_A, 200, 9000), input::GamepadGate::Allowed, t), R::Injected);
    EXPECT_TRUE(mock->IsPlugged(0));
    EXPECT_EQ(mock->Last(0).buttons, XINPUT_GAMEPAD_A);
    EXPECT_EQ(mock->Last(0).leftTrigger, 200);
    EXPECT_EQ(mgr.Counters().connectedSlots, 0b1);
    // Rumble from the "game" reaches the client; repeated identical values are coalesced.
    mock->EmitRumble(0, 180, 40);
    mock->EmitRumble(0, 180, 40);
    {
        std::lock_guard lock(rmu);
        ASSERT_EQ(rumbles.size(), 1u);
        EXPECT_EQ(rumbles[0], (net::GamepadRumbleMsg{0, 180, 40}));
    }
    // Stale / duplicate sequence numbers are dropped.
    EXPECT_EQ(mgr.Apply(Pad(0, 1, XINPUT_GAMEPAD_B), input::GamepadGate::Allowed, t += 1000), R::RejectedStale);
    EXPECT_EQ(mock->Last(0).buttons, XINPUT_GAMEPAD_A);
    // Each closed gate neutralises immediately (and stops the client's motors) and rejects the packet.
    for (auto gate : {input::GamepadGate::Locked, input::GamepadGate::Unfocused, input::GamepadGate::Disabled,
                      input::GamepadGate::LocalPriority}) {
        EXPECT_EQ(mgr.Apply(Pad(0, static_cast<std::uint32_t>(t), XINPUT_GAMEPAD_X, 50), input::GamepadGate::Allowed, t += 1000), R::Injected);
        EXPECT_FALSE(mock->Last(0).IsNeutral());
        EXPECT_EQ(mgr.Apply(Pad(0, static_cast<std::uint32_t>(t), XINPUT_GAMEPAD_Y, 99), gate, t += 1000), R::RejectedGate) << input::ToString(gate);
        EXPECT_TRUE(mock->Last(0).IsNeutral()) << input::ToString(gate);
        EXPECT_TRUE(mock->IsPlugged(0));  // stays plugged: the game keeps its controller
        mock->EmitRumble(0, 7, 7);  // the game cannot rumble through a closed gate
    }
    {
        std::lock_guard lock(rmu);
        EXPECT_EQ(rumbles.size(), 2u);  // the original rumble + one "motors off" when the first gate closed
        EXPECT_EQ(rumbles.back(), (net::GamepadRumbleMsg{0, 0, 0}));
    }
    // Explicit neutralisation (Emergency Lock / input disabled by the host UI).
    EXPECT_EQ(mgr.Apply(Pad(0, static_cast<std::uint32_t>(t), XINPUT_GAMEPAD_START), input::GamepadGate::Allowed, t += 1000), R::Injected);
    mgr.NeutralizeAll();
    EXPECT_TRUE(mock->Last(0).IsNeutral());
    // Rate abuse: a burst far above 500/s is cut by the token bucket and never injected.
    const auto before = mgr.Counters();
    int rateRejected = 0;
    for (int i = 0; i < 300; ++i) {
        if (mgr.Apply(Pad(1, 1000 + i, XINPUT_GAMEPAD_A), input::GamepadGate::Allowed, t) == R::RejectedRate) ++rateRejected;
    }
    EXPECT_GT(rateRejected, 200);
    EXPECT_LE(mgr.Counters().injected - before.injected, 70u);
    // Invalid slot (cannot come from the decoder, defended anyway) and malformed transport payloads are counted.
    EXPECT_EQ(mgr.Apply(Pad(9, 5), input::GamepadGate::Allowed, t += 1'000'000), R::RejectedInvalid);
    mgr.CountMalformed();
    EXPECT_GE(mgr.Counters().rejectedInvalid, 2u);
    // Hot-unplug from the client, then a full unplug (disconnect / session end).
    EXPECT_EQ(mgr.Apply(Pad(1, 5000, 0, 0, 0, false), input::GamepadGate::Allowed, t += 1'000'000), R::Unplugged);
    EXPECT_FALSE(mock->IsPlugged(1));
    mgr.UnplugAll();
    EXPECT_FALSE(mock->IsPlugged(0));
    EXPECT_EQ(mgr.Counters().connectedSlots, 0);
    const auto c = mgr.Counters();
    EXPECT_EQ(c.received, c.injected + c.rejected);
    EXPECT_GT(c.rejectedGate, 0u);
    EXPECT_GT(c.rejectedRate, 0u);
    EXPECT_GT(c.rejectedStale, 0u);
    mgr.ResetCounters();
    EXPECT_EQ(mgr.Counters().received, 0u);
    // After a reset the sequence restarts (new client session).
    EXPECT_EQ(mgr.Apply(Pad(0, 1, XINPUT_GAMEPAD_A), input::GamepadGate::Allowed, t += 1'000'000), R::Injected);
    EXPECT_EQ(mock->Plugs(), 3);  // slot 0, slot 1, slot 0 again
}

TEST(R60GamepadManager, MissingViGEmDegradesGracefully) {
    wchar_t tmp[MAX_PATH]{};
    ::GetTempPathW(MAX_PATH, tmp);
    const auto empty = std::filesystem::path(tmp) / "orbit-r60-no-vigem";
    std::filesystem::create_directories(empty);
    auto backend = input::CreateViGEmGamepadBackend(empty.wstring());  // no ViGEmClient.dll there
    EXPECT_FALSE(backend->Initialize());
    EXPECT_FALSE(backend->Available());
    EXPECT_NE(backend->Status().find("ViGEmClient.dll not found"), std::string::npos) << backend->Status();
    EXPECT_FALSE(backend->Plug(0));
    input::VirtualGamepadManager mgr(input::CreateViGEmGamepadBackend(empty.wstring()));
    EXPECT_FALSE(mgr.BackendAvailable());
    EXPECT_EQ(mgr.Apply(Pad(0, 1, XINPUT_GAMEPAD_A), input::GamepadGate::Allowed, 1'000'000),
              input::VirtualGamepadManager::Result::RejectedUnavailable);
    EXPECT_EQ(mgr.HostStatus(input::GamepadGate::Allowed).backend, net::GamepadBackendState::Unavailable);
    EXPECT_EQ(mgr.Counters().rejectedUnavailable, 1u);
    mgr.NeutralizeAll();
    mgr.UnplugAll();
    std::error_code ec;
    std::filesystem::remove_all(empty, ec);
}

TEST(R60GamepadClient, ForwarderSendsChangesKeepaliveNeutralAndDisconnect) {
    input::GamepadForwarder fwd({0, 500'000});
    input::PadArray pads{};
    pads[0].connected = true;
    pads[0].report.buttons = XINPUT_GAMEPAD_A;
    pads[0].report.thumbLX = 1000;
    std::int64_t t = 10'000'000;
    auto out = fwd.Tick(pads, true, t);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_TRUE(out[0].connected);
    EXPECT_EQ(out[0].buttons, XINPUT_GAMEPAD_A);
    EXPECT_EQ(out[0].seq, 1u);
    EXPECT_TRUE(fwd.Tick(pads, true, t += 8000).empty());            // unchanged: nothing
    EXPECT_EQ(fwd.Tick(pads, true, t += 500'000).size(), 1u);       // keepalive
    pads[0].report.buttons = 0;
    out = fwd.Tick(pads, true, t += 8000);                           // change: immediately
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].buttons, 0);
    pads[0].report.buttons = XINPUT_GAMEPAD_B;
    pads[0].report.leftTrigger = 255;
    (void)fwd.Tick(pads, true, t += 8000);
    // Focus lost / input paused: one neutral state, then silence (no stuck button, no spam).
    out = fwd.Tick(pads, false, t += 8000);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_TRUE(out[0].IsNeutral());
    EXPECT_TRUE(out[0].connected);
    EXPECT_TRUE(fwd.Tick(pads, false, t += 600'000).empty());
    EXPECT_EQ(fwd.Neutralizations(), 1u);
    // Back in focus: the held state is sent again.
    out = fwd.Tick(pads, true, t += 8000);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].buttons, XINPUT_GAMEPAD_B);
    // Hot-plug: slot 2 appears, slot 0 is unplugged.
    pads[2].connected = true;
    pads[0].connected = false;
    out = fwd.Tick(pads, true, t += 8000);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].slot, 0);
    EXPECT_FALSE(out[0].connected);
    EXPECT_EQ(out[1].slot, 2);
    EXPECT_TRUE(out[1].connected);
    EXPECT_EQ(fwd.ForwardedCount(), 1);
    // Session end: "disconnected" for every forwarded slot; sequence numbers only grow.
    out = fwd.DisconnectAll();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].slot, 2);
    EXPECT_FALSE(out[0].connected);
    EXPECT_GT(out[0].seq, 5u);
    EXPECT_EQ(fwd.ForwardedCount(), 0);
    // Radial deadzone: inside -> centred, outside -> rescaled, 0 % -> exact pass-through.
    input::GamepadReport r;
    r.thumbLX = 3000;
    r.thumbRY = 30000;
    const auto dz = input::ApplyRadialDeadzone(r, 15);
    EXPECT_EQ(dz.thumbLX, 0);
    EXPECT_GT(dz.thumbRY, 28000);
    EXPECT_LT(dz.thumbRY, 30000);
    EXPECT_EQ(input::ApplyRadialDeadzone(r, 0), r);
    r.thumbLX = -32768;
    r.thumbLY = -32768;
    const auto corner = input::ApplyRadialDeadzone(r, 10);
    EXPECT_LE(std::abs(corner.thumbLX), 32767);
}

TEST(R60GamepadClient, ReaderHotPlugProbingAndRumbleWithFakeXInput) {
    g_fakeConnectedMask = 0b0001;
    for (auto& c : g_fakeGetCalls) c = 0;
    g_fakeSetCalls = 0;
    {
        input::GamepadReader reader(&FakeGetState, &FakeSetState);
        ASSERT_TRUE(reader.Available());
        std::int64_t t = 5'000'000;
        auto pads = reader.Poll(t);
        EXPECT_TRUE(pads[0].connected);
        EXPECT_FALSE(pads[1].connected);
        EXPECT_EQ(pads[0].report.buttons, XINPUT_GAMEPAD_A);  // 0x0400 stripped
        EXPECT_EQ(pads[0].report.rightTrigger, 77);
        EXPECT_EQ(pads[0].report.thumbRY, -20000);
        for (int i = 0; i < 10; ++i) (void)reader.Poll(t += 8000);  // 80 ms: empty slots are not re-probed
        EXPECT_EQ(g_fakeGetCalls[0].load(), 11);
        EXPECT_EQ(g_fakeGetCalls[3].load(), 1);
        g_fakeConnectedMask = 0b1001;  // controller 3 plugged in
        pads = reader.Poll(t += input::GamepadReader::kEmptySlotProbeUs);
        EXPECT_TRUE(pads[3].connected);
        EXPECT_EQ(reader.ConnectedCount(), 2);
        reader.SetRumble(3, 255, 128);
        EXPECT_EQ(g_fakeLastVibration.load(), (65535u << 16) | (128u * 257u));
        reader.SetRumble(1, 255, 255);  // not connected: ignored
        EXPECT_EQ(g_fakeSetCalls.load(), 1);
        g_fakeConnectedMask = 0b0001;  // controller 3 unplugged
        pads = reader.Poll(t += 8000);
        EXPECT_FALSE(pads[3].connected);
        EXPECT_EQ(reader.ConnectedCount(), 1);
        reader.SetRumble(0, 10, 0);
    }  // destructor turns the motors off
    EXPECT_EQ(g_fakeLastVibration.load(), 0u);
}

// End to end over TLS loopback through the real StreamServer + GameSessionCoordinator with the mock backend:
// connect -> plug slot 0 -> buttons/stick/trigger -> rumble back to the client -> Emergency Lock neutralises and
// rejects -> focus loss neutralises -> malformed / invalid-slot / burst packets rejected without dropping the
// session -> keyboard still works -> disconnect unplugs; counters reset for the next client.
TEST(R60GamepadLoopback, EndToEndWithMockBackend) {
    DataDirSandbox sandbox("r60-gamepad");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47962);
    h.closeDelay = 50ms;
    auto backend = std::make_unique<input::MockVirtualGamepadBackend>(true);
    auto* mock = backend.get();
    h.coord->SetGamepadBackendForTesting(std::move(backend));
    ASSERT_TRUE(h.server->Start().has_value());

    Peer c;
    std::mutex mu;
    std::vector<net::GamepadRumbleMsg> rumbles;
    std::optional<net::GamepadHostStatusMsg> hostStatus;
    c.onOther = [&](const net::Message& m) {
        std::lock_guard lock(mu);
        if (m.header.type == net::MessageType::GamepadRumble) {
            if (auto r = net::DecodeGamepadRumble(m.payload)) rumbles.push_back(*r);
        } else if (m.header.type == net::MessageType::GamepadHostStatus) {
            if (auto s = net::DecodeGamepadHostStatus(m.payload)) hostStatus = *s;
        }
    };
    ASSERT_TRUE(c.Connect(h, "r60-gamepad"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 3000));
    ASSERT_TRUE(c.SendPrefs(client::PreferenceFlags(client::ParseSettings("prefer_udp_transport = false\n"))));
    ASSERT_TRUE(WaitFor([&] { return h.server->ClientSupportsGamepad(); }, 3000));
    ASSERT_TRUE(c.Launch());
    ASSERT_TRUE(WaitFor([&] { return h.coord->SessionState() == net::GameSessionState::Playing; }, 3000));

    // Before the game window is focused / input authorised, packets are rejected.
    std::uint32_t seq = 1;
    auto send = [&](net::GamepadStateV2Msg m) { return c.ch->Send(net::MessageType::GamepadState, net::Encode(m)).has_value(); };
    ASSERT_TRUE(send(Pad(0, seq++, XINPUT_GAMEPAD_A)));
    ASSERT_TRUE(WaitFor([&] { return h.coord->GamepadStats().rejectedGate >= 1; }, 2000));
    EXPECT_FALSE(mock->IsPlugged(0));

    std::atomic<bool> focused{true};
    const HWND fakeGame = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(0x6060));
    h.coord->SetInputTargetForTesting(fakeGame, [&](HWND) { return focused.load(); });
    ASSERT_TRUE(WaitFor([&] { return h.coord->CurrentGamepadGate() == input::GamepadGate::Allowed; }, 2000));

    // Plug + buttons / stick / trigger.
    auto pressed = Pad(0, seq++, XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_DPAD_UP, 180, -12000);
    pressed.rightTrigger = 33;
    pressed.thumbRY = 31000;
    ASSERT_TRUE(send(pressed));
    ASSERT_TRUE(WaitFor([&] { return mock->IsPlugged(0) && mock->Last(0).buttons == (XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_DPAD_UP); }, 2000));
    EXPECT_EQ(mock->Last(0).leftTrigger, 180);
    EXPECT_EQ(mock->Last(0).rightTrigger, 33);
    EXPECT_EQ(mock->Last(0).thumbLX, -12000);
    EXPECT_EQ(mock->Last(0).thumbRY, 31000);
    EXPECT_TRUE(WaitFor([&] {
        std::lock_guard lock(mu);
        return hostStatus && hostStatus->backend == net::GamepadBackendState::Ready && hostStatus->connectedSlots == 1;
    }, 3000));

    // Rumble round trip: game -> virtual pad -> Host -> Client.
    mock->EmitRumble(0, 200, 50);
    ASSERT_TRUE(WaitFor([&] {
        std::lock_guard lock(mu);
        return !rumbles.empty() && rumbles.back() == net::GamepadRumbleMsg{0, 200, 50};
    }, 2000));

    // Emergency Lock (host input lock): neutralised at once, motors stopped, further packets rejected.
    h.coord->SetHostInputLocked(true);
    EXPECT_TRUE(mock->Last(0).IsNeutral());
    EXPECT_TRUE(WaitFor([&] {
        std::lock_guard lock(mu);
        return rumbles.back() == net::GamepadRumbleMsg{0, 0, 0};
    }, 2000));
    const auto rejectedBeforeLock = h.coord->GamepadStats().rejectedGate;
    ASSERT_TRUE(send(Pad(0, seq++, XINPUT_GAMEPAD_B, 255)));
    ASSERT_TRUE(WaitFor([&] { return h.coord->GamepadStats().rejectedGate > rejectedBeforeLock; }, 2000));
    EXPECT_TRUE(mock->Last(0).IsNeutral());
    const auto rumbleCount = [&] {
        std::lock_guard lock(mu);
        return rumbles.size();
    };
    const auto nRumble = rumbleCount();
    mock->EmitRumble(0, 90, 90);  // the game cannot rumble the client while locked
    std::this_thread::sleep_for(150ms);
    EXPECT_EQ(rumbleCount(), nRumble);

    // Unlock: input flows again.
    h.coord->SetHostInputLocked(false);
    ASSERT_TRUE(WaitFor([&] { return h.coord->CurrentGamepadGate() == input::GamepadGate::Allowed; }, 2000));
    ASSERT_TRUE(send(Pad(0, seq++, XINPUT_GAMEPAD_X, 10)));
    ASSERT_TRUE(WaitFor([&] { return mock->Last(0).buttons == XINPUT_GAMEPAD_X; }, 2000));

    // Focus loss on the Host (game window not in the foreground): neutralised and rejected.
    focused = false;
    const auto rejectedBeforeFocus = h.coord->GamepadStats().rejectedGate;
    ASSERT_TRUE(send(Pad(0, seq++, XINPUT_GAMEPAD_Y, 99)));
    ASSERT_TRUE(WaitFor([&] { return h.coord->GamepadStats().rejectedGate > rejectedBeforeFocus; }, 2000));
    EXPECT_TRUE(mock->Last(0).IsNeutral());
    EXPECT_EQ(h.coord->CurrentGamepadGate(), input::GamepadGate::Unfocused);
    focused = true;

    // Malformed payload, invalid slot and a burst: dropped and counted, session stays up.
    auto bad = net::Encode(Pad(0, seq++));
    bad[1] = 7;
    ASSERT_TRUE(c.ch->Send(net::MessageType::GamepadState, bad).has_value());
    ASSERT_TRUE(c.ch->Send(net::MessageType::GamepadState, std::vector<std::uint8_t>(5, 0xAB)).has_value());
    ASSERT_TRUE(WaitFor([&] { return h.coord->GamepadStats().rejectedInvalid >= 2; }, 2000));
    for (int i = 0; i < 1000; ++i) ASSERT_TRUE(send(Pad(1, seq++, XINPUT_GAMEPAD_A)));  // ~2 s of tokens in one burst
    ASSERT_TRUE(WaitFor([&] { return h.coord->GamepadStats().received >= 1005; }, 5000));
    EXPECT_GT(h.coord->GamepadStats().rejectedRate, 0u);
    EXPECT_FALSE(c.closed.load());
    EXPECT_EQ(h.server->Stats().state, host::SessionState::Streaming);

    // Keyboard / mouse path is independent of the controller path.
    const auto diagBefore = h.coord->InputDiagnostics();
    net::InputEventMsg key;
    key.kind = 1;
    key.code = 0x41;  // 'A'
    key.pressed = 1;
    key.generation = diagBefore.generation;
    ASSERT_TRUE(c.ch->Send(net::MessageType::InputEvent, net::Encode(key)).has_value());
    key.pressed = 0;
    ASSERT_TRUE(c.ch->Send(net::MessageType::InputEvent, net::Encode(key)).has_value());
    EXPECT_TRUE(WaitFor([&] { return h.coord->InputDiagnostics().injected >= diagBefore.injected + 2; }, 2000));

    // Disconnect: every virtual controller is unplugged before the session state goes away.
    const auto stats = h.coord->GamepadStats();
    EXPECT_EQ(stats.received, stats.injected + stats.rejected);
    EXPECT_GE(stats.injected, 3u);
    c.Close(true);
    ASSERT_TRUE(BackToListening(h));
    EXPECT_FALSE(mock->IsPlugged(0));
    EXPECT_FALSE(mock->IsPlugged(1));
    EXPECT_EQ(h.coord->GamepadStats().connectedSlots, 0);

    // Next client: counters start from zero.
    Peer c2;
    ASSERT_TRUE(c2.Connect(h, "r60-gamepad-2"));
    ASSERT_TRUE(WaitFor([&] { return h.coord->GamepadStats().received == 0 && h.server->Stats().state == host::SessionState::Streaming; }, 3000));
    c2.Close(true);
    EXPECT_TRUE(BackToListening(h));
}

}  // namespace orbit

// ---- Stage 3: diagnostics, report and version ----------------------------------------------------------------

namespace orbit {

TEST(R60Version, BuildLabel) { EXPECT_EQ(kBuildLabel.substr(0, 1), "R"); }  // exact label: R70Version.BuildLabel

TEST(R60Diagnostics, ClientReportCarriesLabelAndGamepadSummary) {
    const Language prev = CurrentLanguage();
    SetCurrentLanguage(Language::PortugueseBr);
    client::ShellModel m;
    m.gamepad.enabled = true;
    m.gamepad.xinputAvailable = true;
    m.gamepad.detected = 2;
    m.gamepad.forwarded = 1;
    m.gamepad.sent = 345;
    m.gamepad.neutralized = 3;
    std::wstring text = client::ClientShell::BuildDiagnosticsText(m);
    EXPECT_NE(text.find(L"(" + std::wstring(kBuildLabel.begin(), kBuildLabel.end()) + L")"), std::wstring::npos) << text.substr(0, 80);
    EXPECT_NE(text.find(L"Gamepad (client): enabled=true xinput=true detected=2 forwarded=1 sent=345 neutralized=3"), std::wstring::npos);
    EXPECT_NE(text.find(L"Gamepad (host): no status"), std::wstring::npos);
    EXPECT_EQ(client::ClientGamepadText(m.gamepad), L"2 detectado(s) · 1 encaminhado(s)");
    EXPECT_EQ(client::HostGamepadText(m.gamepad), L"Sem status (Host anterior ao R6.0 ou desconectado)");

    m.gamepad.host = net::GamepadHostStatusMsg{net::GamepadBackendState::Ready, 0b0001, 120, 118, 2, 0};
    text = client::ClientShell::BuildDiagnosticsText(m);
    EXPECT_NE(text.find(L"Gamepad (host): backend=ready connectedSlots=0x1 received=120 injected=118 rejected=2"), std::wstring::npos);
    EXPECT_EQ(client::HostGamepadText(m.gamepad), L"ViGEmBus pronto · 1 conectado(s)");
    m.gamepad.host->backend = net::GamepadBackendState::Unavailable;
    EXPECT_EQ(client::HostGamepadText(m.gamepad), L"ViGEmBus indisponível no Host");
    m.gamepad.host->backend = net::GamepadBackendState::Disabled;
    EXPECT_EQ(client::HostGamepadText(m.gamepad), L"ViGEmBus pronto · entrada pausada");
    m.gamepad.enabled = false;
    EXPECT_EQ(client::ClientGamepadText(m.gamepad), L"Desativado nas configurações");
    m.gamepad.enabled = true;
    m.gamepad.xinputAvailable = false;
    EXPECT_EQ(client::ClientGamepadText(m.gamepad), L"XInput indisponível neste PC");
    SetCurrentLanguage(prev);
}

TEST(R60Diagnostics, HostSummaryShowsViGEmStateAndCounters) {
    const Language prev = CurrentLanguage();
    SetCurrentLanguage(Language::PortugueseBr);
    host::HostModel m;
    std::wstring s = host::HostNetworkSummary(m);
    EXPECT_NE(s.find(L"OrbitStream Host " + std::wstring(kBuildLabel.begin(), kBuildLabel.end())), std::wstring::npos) << s.substr(0, 60);
    EXPECT_NE(s.find(L"Controle virtual (Xbox 360): ViGEmBus indisponível — teclado/mouse não afetados"), std::wstring::npos);
    m.gamepadBackendReady = true;
    m.gamepadSlots = 0b0011;
    m.gamepadReceived = 50;
    m.gamepadInjected = 47;
    m.gamepadRejected = 3;
    s = host::HostNetworkSummary(m);
    EXPECT_NE(s.find(L"ViGEmBus pronto · 2 conectado(s) · recebidos 50, injetados 47, rejeitados 3"), std::wstring::npos);
    EXPECT_EQ(host::HostGamepadStatusText(m, false), L"ViGEmBus pronto · 2 conectado(s)");
    SetCurrentLanguage(prev);
}

}  // namespace orbit
