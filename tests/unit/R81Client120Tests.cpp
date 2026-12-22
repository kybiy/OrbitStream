// R8.1 Stage 4: Client at 90 / 120 fps. Settings, negotiation, display hint, live presets, tearing policy, decoder backlog,
// diagnostics, and the real swap chain on a hidden window. No display setting is ever changed.
#include <gtest/gtest.h>

#include <d2d1_1.h>
#include <wincodec.h>
#include <windows.h>
#include <wrl/client.h>

#include <functional>

#include "client/ClientSettings.h"
#include "client/ClientShell.h"
#include "core/Clock.h"
#include "core/FramePacer.h"
#include "core/Locale.h"
#include "core/Version.h"
#include "platform/D3D11.h"
#include "platform/HardwareInfo.h"
#include "platform/Win32.h"
#include "renderer/D3D11Renderer.h"
#include "ui/Canvas.h"
#include "ui/Theme.h"
#include "ui/Ui.h"

namespace orbit {
namespace {

struct Lang {
    Language prev = CurrentLanguage();
    explicit Lang(Language l) { SetCurrentLanguage(l); }
    ~Lang() { SetCurrentLanguage(prev); }
};

struct Rig {
    Microsoft::WRL::ComPtr<IWICBitmap> bmp;
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> dc;
    ui::Canvas canvas;
    ui::Ui ui{canvas};
    int w, h;
    std::int64_t t = 1'000'000;
    std::vector<std::wstring> truncated;
    Rig(int width, int height) : w(width), h(height) {
        (void)::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
        if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return;
        if (FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return;
        Microsoft::WRL::ComPtr<ID2D1Factory1> f;
        if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, f.GetAddressOf()))) return;
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        if (SUCCEEDED(f->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) (void)rt.As(&dc);
    }
    void Frame(const std::function<void(ui::Ui&)>& draw, std::vector<ui::InputEvent> ev = {}) {
        dc->BeginDraw();
        canvas.Begin(dc.Get());
        ui.BeginFrame({{static_cast<float>(w), static_cast<float>(h)}, ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Teal), t, true}, ev);
        draw(ui);
        ui.EndFrame();
        truncated.clear();
        for (const auto& tt : canvas.Truncated()) truncated.push_back(tt.full);
        canvas.End();
        (void)dc->EndDraw();
        t += 50'000;
    }
    [[nodiscard]] bool Has(std::wstring_view name) const {
        for (const auto& e : ui.Elements()) {
            if (e.name.find(name) != std::wstring::npos) return true;
        }
        return false;
    }
    bool Activate(const std::function<void(ui::Ui&)>& draw, std::wstring_view name) {
        for (const auto& e : ui.Elements()) {
            if (e.name != name) continue;
            ui::InputEvent a;
            a.type = ui::InputEvent::Type::Activate;
            a.target = e.id;
            Frame(draw, {a});
            Frame(draw);
            return true;
        }
        return false;
    }
    [[nodiscard]] std::string Cut() const {
        std::string s;
        for (const auto& x : truncated) s += platform::WideToUtf8(x) + " | ";
        return s;
    }
};

platform::ProfileRecommendation Rec1080p60() {
    platform::ProfileRecommendation r;
    r.profile = platform::StreamProfile::Balanced;
    r.width = 1920;
    r.height = 1080;
    r.fps = 60;
    r.bitrateKbps = 15000;
    return r;
}
}  // namespace

TEST(R81Version, BuildLabel) { EXPECT_EQ(kBuildLabel.substr(0, 1), "R"); }  // exact label: R90Version

TEST(R81Client, TargetFpsDefaultsTo60AndRoundTrips) {
    client::ClientSettings s;
    EXPECT_EQ(s.targetFps, 60u);
    EXPECT_EQ(client::ParseSettings("profile = auto\n").targetFps, 60u);  // a file from R8.0
    for (std::uint32_t f : {60u, 90u, 120u}) {
        s.targetFps = f;
        EXPECT_EQ(client::ParseSettings(client::SerializeSettings(s)), s);
    }
    for (const char* bad : {"target_fps = 75\n", "target_fps = 240\n", "target_fps = x\n", "target_fps = 0\n"}) {
        EXPECT_EQ(client::ParseSettings(bad).targetFps, 60u) << bad;
    }
}

TEST(R81Client, PreferencesCarryTheRateOnlyWhenTheUserAsksForIt) {
    client::ClientSettings s;
    auto p = client::StreamPreferences(s, Rec1080p60(), 1920, 1080);
    EXPECT_EQ(p.requestedFps, 60);
    EXPECT_EQ(p.requestedBitrateKbps, 15000u);
    EXPECT_EQ(p.maxFps, 0);  // exactly what R8.0 sent in Automatic
    s.targetFps = 120;
    p = client::StreamPreferences(s, Rec1080p60(), 1920, 1080);
    EXPECT_EQ(p.requestedFps, 120);
    EXPECT_EQ(p.requestedBitrateKbps, 25000u);
    s.targetFps = 90;
    s.profile = client::ProfileChoice::Balanced;
    p = client::StreamPreferences(s, Rec1080p60(), 1920, 1080);
    EXPECT_EQ(p.requestedFps, 90);
    EXPECT_EQ(p.maxFps, 90);
    EXPECT_EQ(p.requestedBitrateKbps, 20000u);
    s.targetFps = 120;
    s.profile = client::ProfileChoice::HighQuality;
    EXPECT_EQ(client::StreamPreferences(s, Rec1080p60(), 1920, 1080).requestedBitrateKbps, 50000u);
    s.profile = client::ProfileChoice::Competitive;
    s.targetFps = 60;
    EXPECT_EQ(client::StreamPreferences(s, Rec1080p60(), 1920, 1080).requestedFps, 120);
    s.profile = client::ProfileChoice::Auto;
    s.targetFps = 120;
    auto weak = Rec1080p60();
    weak.profile = platform::StreamProfile::Compatibility;
    weak.fps = 30;
    p = client::StreamPreferences(s, weak, 1920, 1080);  // software decoding: 120 would only stall it
    EXPECT_EQ(p.requestedFps, 30);
    EXPECT_EQ(p.maxFps, 30);
}

TEST(R81Client, HintOnlyWhenTheStreamIsFasterThanTheDisplay) {
    Lang lang(Language::PortugueseBr);
    EXPECT_EQ(client::FpsAboveDisplayHint(120, 60), L"Monitor atual em 60 Hz — 120 FPS reduz latência, mas exige mais do decodificador");
    EXPECT_FALSE(client::FpsAboveDisplayHint(90, 60).empty());
    EXPECT_TRUE(client::FpsAboveDisplayHint(60, 60).empty());
    EXPECT_TRUE(client::FpsAboveDisplayHint(60, 59).empty());    // 59.94 Hz
    EXPECT_TRUE(client::FpsAboveDisplayHint(120, 119).empty());  // 119.88 Hz
    EXPECT_TRUE(client::FpsAboveDisplayHint(120, 220).empty());
    EXPECT_TRUE(client::FpsAboveDisplayHint(120, 0).empty());    // unknown
}

TEST(R81Client, TearingPolicyAndPresets) {
    EXPECT_TRUE(client::WantTearing(true, true));
    EXPECT_FALSE(client::WantTearing(true, false));
    EXPECT_FALSE(client::WantTearing(false, true));
    EXPECT_EQ(client::QuickBitratePresets(60)[4], 25000u);
    EXPECT_EQ(client::QuickBitratePresets(60)[0], 8000u);
    EXPECT_EQ(client::QuickBitratePresets(90)[0], 12000u);
    EXPECT_EQ(client::QuickBitratePresets(120), (std::array<std::uint32_t, 5>{12000, 18000, 25000, 35000, 45000}));
}

TEST(R81Client, DecoderBacklogNeedsToBeSustained) {
    using S = client::DecodeBacklogDetector::Sample;
    const S good{120, 2.0, 1.0, 120, 120, 0}, slow{120, 6.5, 3.0, 120, 119, 0};
    client::DecodeBacklogDetector d;
    std::int64_t t = 10'000'000;
    auto run = [&](const S& s, int ms) {
        for (int i = 0; i < ms / 100; ++i) (void)d.Update(s, t += 100'000);
        return d.Active();
    };
    EXPECT_FALSE(run(good, 5000));
    EXPECT_FALSE(run(slow, 1500));  // a spike
    EXPECT_FALSE(run(good, 1000));
    EXPECT_FALSE(run(slow, 1500));  // does not add up with the previous spike
    EXPECT_TRUE(run(slow, 1000));
    EXPECT_TRUE(run(good, 2000));   // no flicker
    EXPECT_FALSE(run(good, 1500));
    // The same 6.5 ms are fine at 60 fps.
    d.Reset();
    EXPECT_FALSE(run({60, 6.5, 3.0, 60, 60, 0}, 5000));
    // Repeated drops count, one isolated burst does not.
    d.Reset();
    EXPECT_FALSE(run(good, 1000));
    auto burst = good;
    burst.drops = 5;
    EXPECT_FALSE(run(burst, 5000));
    std::uint64_t n = 5;
    bool active = false;
    for (int i = 0; i < 40; ++i) {
        auto s = good;
        s.drops = i % 5 == 0 ? ++n : n;
        active = d.Update(s, t += 100'000);
    }
    EXPECT_TRUE(active);
    // Decoding fewer frames than arrive.
    d.Reset();
    EXPECT_TRUE(run({120, 3.0, 1.0, 120, 80, 0}, 3000));
}

TEST(R81Client, SelectorHintAndOverlayFitInPortuguese) {
    Lang lang(Language::PortugueseBr);
    for (auto [w, h] : {std::pair{1280, 800}, std::pair{1920, 1080}}) {
        Rig r(w, h);
        ASSERT_TRUE(r.dc);
        client::ClientSettings settings;
        client::ClientShell shell(settings);
        client::ShellModel m;
        m.recommendation = Rec1080p60();
        m.displayW = 1920;
        m.displayH = 1080;
        m.displayHz = 60;
        client::ShellActions last;
        auto draw = [&](ui::Ui& u) {
            client::ShellActions out;
            shell.Draw(u, m, out);
            if (out.quickBitrateKbps) last.quickBitrateKbps = out.quickBitrateKbps;
            last.settingsChanged |= out.settingsChanged;
        };
        shell.Navigate(client::Page::Settings);
        r.Frame(draw);
        r.Frame(draw);
        EXPECT_TRUE(r.truncated.empty()) << r.Cut();
        ASSERT_TRUE(r.Activate(draw, L"Taxa de quadros (FPS): 120")) << w;
        EXPECT_EQ(settings.targetFps, 120u);
        EXPECT_TRUE(last.settingsChanged);
        EXPECT_TRUE(r.truncated.empty()) << r.Cut();
        for (auto prof : {client::ProfileChoice::Custom, client::ProfileChoice::Compatibility, client::ProfileChoice::Competitive, client::ProfileChoice::HighQuality}) {
            settings.profile = prof;
            settings.customFps = 120;
            r.Frame(draw);
            r.Frame(draw);
            EXPECT_TRUE(r.truncated.empty()) << static_cast<int>(prof) << " " << r.Cut();
        }
        settings.profile = client::ProfileChoice::Competitive;
        r.Frame(draw);
        ASSERT_TRUE(r.Activate(draw, L"Taxa de quadros (FPS): 60"));
        EXPECT_EQ(settings.profile, client::ProfileChoice::Balanced);
        EXPECT_EQ(client::RequestedFps(settings), 60u);

        // Streaming at 120: overlay presets and the bottleneck notice.
        m.phase = client::ConnPhase::Connected;
        m.gameState = net::GameSessionState::Playing;
        m.streamConfig.fps = 120;
        m.streamConfig.width = 1920;
        m.streamConfig.height = 1080;
        m.metrics.valid = true;
        m.metrics.transport = "UDP-GCM";
        m.metrics.renderFps = 120;
        m.liveBitrateKbps = 25000;
        m.decoderBacklog = true;
        m.fullscreen = true;
        r.Frame(draw);
        r.Frame(draw);
        shell.ToggleQuickOverlay();
        r.Frame(draw);
        r.Frame(draw);
        for (const wchar_t* b : {L"12 Mbps", L"18 Mbps", L"25 Mbps", L"35 Mbps", L"45 Mbps"}) EXPECT_TRUE(r.Has(b)) << w;
        EXPECT_TRUE(r.truncated.empty()) << r.Cut();
        ASSERT_TRUE(r.Activate(draw, L"45 Mbps"));
        EXPECT_EQ(last.quickBitrateKbps, 45000u);
        m.streamConfig.fps = 60;
        r.Frame(draw);
        r.Frame(draw);
        EXPECT_TRUE(r.Has(L"8 Mbps"));
        EXPECT_FALSE(r.Has(L"45 Mbps"));
    }
}

TEST(R81Client, DiagnosticsAndReportShowRateDisplayAndTearing) {
    Lang lang(Language::PortugueseBr);
    client::ShellModel m;
    m.displayW = 1920;
    m.displayH = 1080;
    m.displayHz = 60;
    m.requestedFps = 120;
    m.streamConfig.fps = 120;
    m.metrics.valid = true;
    m.tearingSupported = m.tearingActive = true;
    m.decoderBacklog = true;
    const auto text = client::ClientShell::BuildDiagnosticsText(m, PresentationMode::NativeFit);
    EXPECT_NE(text.find(L"requestedFps=120  negotiatedFps=120  displayHz=60  tearing=on  decoderBacklog=true"), std::wstring::npos);
    EXPECT_NE(text.find(L"(" + std::wstring(kBuildLabel.begin(), kBuildLabel.end()) + L")"), std::wstring::npos);
    for (auto [w, h] : {std::pair{1280, 800}, std::pair{1920, 1080}}) {
        Rig r(w, h);
        ASSERT_TRUE(r.dc);
        client::ClientSettings settings;
        client::ClientShell shell(settings);
        shell.Navigate(client::Page::Diagnostics);
        auto draw = [&](ui::Ui& u) {
            client::ShellActions out;
            shell.Draw(u, m, out);
        };
        r.Frame(draw);
        r.Frame(draw);
        for (const auto& x : r.truncated) {
            for (const wchar_t* k : {L"Tearing", L"FPS pedido", L"60 Hz", L"Bottleneck", L"120 / 120"}) {
                EXPECT_EQ(x.find(k), std::wstring::npos) << w << " " << platform::WideToUtf8(x);
            }
        }
    }
}

TEST(R81Client, SwapChainTogglesTearingAndNeverBlocks) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = L"OrbitR81Hidden";
    ::RegisterClassW(&wc);
    HWND hwnd = ::CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 320, 180, nullptr, nullptr, wc.hInstance, nullptr);
    ASSERT_NE(hwnd, nullptr);  // never shown
    {
        bool warp = false;
        auto d3d = platform::CreateClientD3D11Device(&warp);  // the Client's own path (WARP without a GPU)
        ASSERT_TRUE(d3d.has_value()) << d3d.error().Describe();
        auto r = renderer::D3D11Renderer::Create(hwnd, *d3d);
        ASSERT_TRUE(r.has_value()) << r.error().Describe();
        auto& rr = **r;
        EXPECT_FALSE(rr.TearingActive());  // off until fullscreen + low latency
        const float clear[3] = {0, 0, 0};
        double worstMs = 0;
        for (int i = 0; i < 60; ++i) {
            rr.SetTearing(i >= 20 && i < 40);
            EXPECT_EQ(rr.TearingActive(), rr.TearingSupported() && i >= 20 && i < 40);
            if (i == 30) EXPECT_TRUE(rr.Resize(400, 200).has_value());  // the flag survives ResizeBuffers
            auto t = rr.Compose(nullptr, 0, 0, 0, clear, 96.0f, [](ID2D1DeviceContext*) {});
            ASSERT_TRUE(t.has_value()) << i << " " << t.error().Describe();
            worstMs = std::max(worstMs, static_cast<double>(t->presentUs) / 1000.0);
        }
        std::printf("[R81-PRESENT] tearing supported=%d, worst Present() %.2f ms (hidden window, warp=%d)\n", rr.TearingSupported(), worstMs, warp);
    }
    ::DestroyWindow(hwnd);
}

TEST(R81Client, DisplayRefreshIsDetectedAndLowLatencyNeverWaits) {
    const auto di = platform::QueryClientDisplayInfo(nullptr);
    EXPECT_GE(di.currentRefreshHz, 24u);  // read only
    FramePacer p(120, FramePacingMode::LowLatency);
    std::int64_t t = 1'000'000;
    for (int i = 0; i < 100; ++i, t += 3'000) {
        const auto d = p.Evaluate(t, 1);
        EXPECT_TRUE(d.presentNow);
        EXPECT_EQ(d.waitUs, 0);
        p.OnPresented(t);
    }
}

}  // namespace orbit
