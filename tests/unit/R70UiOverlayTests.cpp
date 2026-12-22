// R7.0 Stage 2: Quick Overlay (Ctrl+Alt+O), input isolation, live bitrate, borderless fullscreen geometry and the
// ended-session report fix.
#include "LoopbackHarness.h"

#include <d2d1_1.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "client/ClientSettings.h"
#include "client/ClientShell.h"
#include "core/Geometry.h"
#include "core/Locale.h"
#include "host/LiveStreamControl.h"
#include "ui/Canvas.h"
#include "ui/Theme.h"
#include "ui/Ui.h"

namespace orbit {
using namespace std::chrono_literals;
using namespace orbit::testing;

namespace {

struct LangScope {
    Language prev = CurrentLanguage();
    LangScope() { SetCurrentLanguage(Language::PortugueseBr); }
    ~LangScope() { SetCurrentLanguage(prev); }
};

// Offscreen D2D target + one ClientShell, driven frame by frame with synthetic UI events.
struct ShellRig {
    Microsoft::WRL::ComPtr<IWICBitmap> bmp;
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> dc;
    ui::Canvas canvas;
    ui::Ui ui{canvas};
    client::ClientSettings settings;
    client::ClientShell shell{settings};
    client::ShellModel model;
    int w, h;
    std::int64_t t = 1'000'000;
    std::vector<std::wstring> truncated;

    ShellRig(int width, int height) : w(width), h(height) {
        (void)::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
        if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return;
        if (FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return;
        Microsoft::WRL::ComPtr<ID2D1Factory1> f;
        if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, f.GetAddressOf()))) return;
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        if (FAILED(f->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return;
        (void)rt.As(&dc);
        model.phase = client::ConnPhase::Connected;
        model.gameState = net::GameSessionState::Playing;
        model.metrics.transport = "UDP-GCM";
        model.metrics.renderFps = 60;
        model.metrics.rttMs = 14.2;
        model.metrics.udpLossPct = 0.71;
        model.liveBitrateKbps = 15000;
    }
    [[nodiscard]] bool Ok() const { return dc != nullptr; }

    client::ShellActions Frame(std::vector<ui::InputEvent> ev = {}) {
        client::ShellActions out;
        dc->BeginDraw();
        canvas.Begin(dc.Get());
        ui.BeginFrame({{static_cast<float>(w), static_cast<float>(h)}, ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Teal), t, true}, ev);
        shell.Draw(ui, model, out);
        ui.EndFrame();
        truncated.clear();
        for (const auto& tt : canvas.Truncated()) truncated.push_back(tt.full);
        canvas.End();
        (void)dc->EndDraw();
        t += 50'000;
        return out;
    }
    std::optional<ui::Rect> Find(std::wstring_view name) const {
        for (const auto& e : ui.Elements()) {
            if (e.name == name && e.visible.w > 0) return e.rect;
        }
        return std::nullopt;
    }
    client::ShellActions Click(std::wstring_view name) {
        (void)Frame();  // Elements() lags one frame: show what the last click changed
        (void)Frame();
        const auto r = Find(name);
        if (!r) return {};
        ui::InputEvent mv, down, up;
        mv.type = ui::InputEvent::Type::MouseMove;
        mv.x = down.x = up.x = r->x + r->w / 2;
        mv.y = down.y = up.y = r->y + r->h / 2;
        down.type = ui::InputEvent::Type::MouseDown;
        up.type = ui::InputEvent::Type::MouseUp;
        (void)Frame({mv});
        (void)Frame({down});
        return Frame({up});
    }
};

}  // namespace

// ---- shortcut and state machine ----------------------------------------------------------------------------

TEST(R70Stage2QuickOverlay, CtrlAltOChordIsExactAndLocal) {
    EXPECT_TRUE(client::IsQuickOverlayChord('O', true, true, false));
    EXPECT_FALSE(client::IsQuickOverlayChord('O', true, false, false));   // Ctrl+O goes to the game
    EXPECT_FALSE(client::IsQuickOverlayChord('O', true, true, true));     // Ctrl+Alt+Shift+O
    EXPECT_FALSE(client::IsQuickOverlayChord('O', false, true, false));
    EXPECT_FALSE(client::IsQuickOverlayChord('P', true, true, false));
    // The game menu keeps its own shortcut (default Ctrl+Shift+O), distinct from the Quick Overlay chord.
    EXPECT_EQ(client::ClientSettings{}.overlayShortcut, client::OverlayShortcut::CtrlShiftO);
}

TEST(R70Stage2QuickOverlay, OpenPausesRemoteInputAndEscOrCloseResumes) {
    LangScope lang;
    ShellRig r(1280, 800);
    ASSERT_TRUE(r.Ok());
    (void)r.Frame();  // Playing -> stream page
    ASSERT_EQ(r.shell.CurrentPage(), client::Page::Stream);
    EXPECT_TRUE(r.shell.StreamInputMode(r.model));
    r.shell.ToggleQuickOverlay();
    EXPECT_TRUE(r.shell.QuickOverlayOpen());
    EXPECT_FALSE(r.shell.StreamInputMode(r.model));  // keyboard/mouse/controller forwarding paused
    (void)r.Frame();
    (void)r.Frame();  // Elements() describes the previous frame
    ASSERT_TRUE(r.Find(L"Fechar menu (Esc)").has_value());
    // Esc closes it and remote input resumes.
    ui::InputEvent esc;
    esc.type = ui::InputEvent::Type::KeyDown;
    esc.vk = VK_ESCAPE;
    (void)r.Frame({esc});
    EXPECT_FALSE(r.shell.QuickOverlayOpen());
    EXPECT_TRUE(r.shell.StreamInputMode(r.model));
    // Toggle twice = closed; the game menu and the Quick Overlay are never open together.
    r.shell.ToggleOverlay();
    r.shell.ToggleQuickOverlay();
    EXPECT_TRUE(r.shell.QuickOverlayOpen());
    EXPECT_FALSE(r.shell.OverlayOpen());
    r.shell.ToggleQuickOverlay();
    EXPECT_FALSE(r.shell.QuickOverlayOpen());
    // Leaving the game closes it.
    r.shell.ToggleQuickOverlay();
    r.model.gameState = net::GameSessionState::GameSelection;
    (void)r.Frame();
    EXPECT_FALSE(r.shell.QuickOverlayOpen());
}

TEST(R70Stage2QuickOverlay, ButtonsProduceBitrateTogglesAndActions) {
    LangScope lang;
    ShellRig r(1920, 1080);
    ASSERT_TRUE(r.Ok());
    (void)r.Frame();
    r.shell.ToggleQuickOverlay();
    (void)r.Frame();
    (void)r.Frame();
    auto out = r.Click(L"12 Mbps");
    ASSERT_TRUE(out.quickBitrateKbps.has_value());
    EXPECT_EQ(*out.quickBitrateKbps, 12000u);
    EXPECT_TRUE(r.shell.QuickOverlayOpen());  // stays open for more changes
    out = r.Click(L"Overlay de estatísticas");
    EXPECT_TRUE(out.settingsChanged);
    EXPECT_TRUE(r.settings.showStatsOverlay);
    out = r.Click(L"Tela cheia sem borda");
    ASSERT_TRUE(out.requestedFullscreen.has_value());
    EXPECT_TRUE(*out.requestedFullscreen);
    out = r.Click(L"Áudio mudo");
    EXPECT_TRUE(r.settings.muted);
    out = r.Click(L"Taxa de bits adaptativa (ABR)");
    EXPECT_TRUE(r.settings.adaptiveBitrate);
    out = r.Click(L"Pacing de baixa latência");
    EXPECT_TRUE(r.settings.lowLatencyPacing);
    // "Desconectar e fechar jogo" needs a confirmation click.
    out = r.Click(L"Desconectar e fechar jogo");
    EXPECT_FALSE(out.closeGameAndDisconnect);
    out = r.Click(L"Confirmar fechar");
    EXPECT_TRUE(out.closeGameAndDisconnect);
    EXPECT_FALSE(r.shell.QuickOverlayOpen());
    r.shell.ToggleQuickOverlay();
    (void)r.Frame();
    (void)r.Frame();
    out = r.Click(L"Desconectar");
    EXPECT_TRUE(out.disconnect);
}

TEST(R70Stage2QuickOverlay, FitsWithoutClippingAt1280x800And1920x1080) {
    LangScope lang;
    for (auto [w, h] : {std::pair{1280, 800}, std::pair{1920, 1080}}) {
        ShellRig r(w, h);
        ASSERT_TRUE(r.Ok());
        (void)r.Frame();
        r.shell.ToggleQuickOverlay();
        (void)r.Frame();
        (void)r.Frame();
        for (const auto& s : r.truncated) ADD_FAILURE() << w << "x" << h << " truncated: " << std::string(s.begin(), s.end());
        EXPECT_TRUE(r.Find(L"Menu rápido").has_value() || r.Find(L"Fechar menu (Esc)").has_value());
    }
}

// ---- live bitrate ------------------------------------------------------------------------------------------

TEST(R70Stage2LiveBitrate, DiffAndClampRules) {
    net::ClientPreferencesMsg a, b;
    a.maxBitrateKbps = 15000;
    EXPECT_FALSE(host::DiffLivePreferences(std::nullopt, a).Any());  // launch-time limits, not a live change
    b = a;
    EXPECT_FALSE(host::DiffLivePreferences(a, b).Any());
    b.requestedBitrateKbps = 12000;
    EXPECT_EQ(host::DiffLivePreferences(a, b).bitrateKbps, 12000u);
    b.flags |= net::kPrefFlagAdaptiveBitrate;
    EXPECT_EQ(host::DiffLivePreferences(a, b).adaptiveBitrate, 1);
    EXPECT_EQ(host::ClampLiveBitrateKbps(25000, 20000), 20000u);  // never above the Host's own bitrate
    EXPECT_EQ(host::ClampLiveBitrateKbps(500, 20000), 1000u);
    EXPECT_EQ(host::ClampLiveBitrateKbps(12000, 20000), 12000u);
}

// Loopback: while the game plays, a ClientPreferences with a new bitrate reaches the coordinator as a live
// request (the session monitor hands it to NVENC SetBitrate); the first preferences of a session never do.
TEST(R70Stage2LiveBitrate, PreferencesDuringPlayReachHostAsLiveRequest) {
    DataDirSandbox sandbox("r70-livebr");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47974);
    h.closeDelay = 50ms;
    ASSERT_TRUE(h.server->Start().has_value());
    Peer c;
    StartStreaming(h, c, "r70-livebr");
    ASSERT_TRUE(WaitFor([&] { return h.coord->SessionState() == net::GameSessionState::Playing; }, 3000));
    EXPECT_EQ(h.coord->PendingLiveBitrateKbps(), 0u);
    net::ClientPreferencesMsg p;
    p.preferredCodec = 1;
    p.flags = net::kPrefFlagUdpMedia | net::kPrefFlagUdpV2;
    p.maxBitrateKbps = p.requestedBitrateKbps = 12000;  // Quick Overlay "12 Mbps"
    ASSERT_TRUE(c.ch->Send(net::MessageType::ClientPreferences, net::Encode(p)).has_value());
    ASSERT_TRUE(WaitFor([&] { return h.coord->PendingLiveBitrateKbps() == 12000u; }, 3000));
    EXPECT_EQ(h.server->Stats().transport, net::UdpTransportState::UdpActive);  // no renegotiation, UDP untouched
    c.Close(true);
    EXPECT_TRUE(BackToListening(h));
}

// ---- borderless fullscreen geometry ------------------------------------------------------------------------

TEST(R70Stage2Fullscreen, BorderlessBoundsAndPixelExactMappingInBothModes) {
    // Borderless fullscreen covers the whole monitor (taskbar area included), also on a secondary monitor.
    const auto b = ComputeBorderlessFullscreenBounds(MonitorBounds{1920, 0, 3840, 1080, 96});
    EXPECT_EQ(b.left, 1920);
    EXPECT_EQ(b.top, 0);
    EXPECT_EQ(b.Width(), 1920);
    EXPECT_EQ(b.Height(), 1080);

    ViewportDiagnosticInput in;
    in.clientMonitorW = 1920;
    in.clientMonitorH = 1080;
    in.frameW = 1920;
    in.frameH = 1080;
    in.captureW = 1920;
    in.captureH = 1080;
    // Windowed (title bar + taskbar): 16:9 frame in a 1904x1001 client area -> pillarbox from the chrome.
    in.clientViewportW = 1904;
    in.clientViewportH = 1001;
    EXPECT_EQ(ClassifyLetterboxOrigin(in), LetterboxOrigin::WindowedChromeAspectMismatch);
    const auto win = ComputePresentationRects(1920, 1080, 1904, 1001, PresentationMode::NativeFit);
    EXPECT_TRUE(win.hasLetterbox);
    // Windowed mapping keeps square pixels: one scale on both axes (within the even-pixel rounding).
    const double sx = static_cast<double>(win.dst.Width()) / win.src.Width(), sy = static_cast<double>(win.dst.Height()) / win.src.Height();
    EXPECT_NEAR(sx, sy, 2.0 / win.src.Height());
    // Borderless fullscreen 1920x1080: no bars and an exact 1:1 mapping (viewport pixel == stream pixel).
    in.clientFullscreen = true;
    in.clientViewportW = 1920;
    in.clientViewportH = 1080;
    EXPECT_EQ(ClassifyLetterboxOrigin(in), LetterboxOrigin::None);
    const auto fs = ComputePresentationRects(1920, 1080, 1920, 1080, PresentationMode::NativeFit);
    EXPECT_FALSE(fs.hasLetterbox);
    EXPECT_EQ(fs.dst.left, 0);
    EXPECT_EQ(fs.dst.top, 0);
    EXPECT_EQ(fs.dst.Width(), 1920);
    EXPECT_EQ(fs.dst.Height(), 1080);
    EXPECT_EQ(fs.src.Width(), 1920);
    EXPECT_EQ(fs.src.Height(), 1080);
}

// ---- report snapshot fix -----------------------------------------------------------------------------------

TEST(R70Stage2Report, EndedSessionKeepsClientInputCounters) {
    client::ShellModel m;
    m.metrics.valid = false;  // session ended
    m.lastSessionMetrics.valid = true;
    m.lastSessionMetrics.inputCaptured = 37659;
    m.lastSessionMetrics.inputSent = 37394;
    m.lastSessionMetrics.inputSuppressed = 265;
    m.inputCaptured = m.inputSent = m.inputSuppressed = 0;  // live counters already reset
    const auto text = client::ClientShell::BuildDiagnosticsText(m);
    EXPECT_NE(text.find(L"Session: ended"), std::wstring::npos);
    EXPECT_NE(text.find(L"Input (client): captured=37659 sent=37394 held-back=265 (ended session)"), std::wstring::npos);
    // Live session: the live counters.
    m.metrics.valid = true;
    m.inputCaptured = 10;
    m.inputSent = 9;
    m.inputSuppressed = 1;
    EXPECT_NE(client::ClientShell::BuildDiagnosticsText(m).find(L"Input (client): captured=10 sent=9 held-back=1\n"), std::wstring::npos);
}

}  // namespace orbit
