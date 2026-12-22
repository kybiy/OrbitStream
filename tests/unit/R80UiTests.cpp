// R8.0 Stage 3: version label, Direct-P2P UI (Host settings section, Client mode selector), diagnostics fields.
#include <gtest/gtest.h>

#include <d2d1_1.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <functional>

#include "client/ClientSettings.h"
#include "client/ClientShell.h"
#include "core/Clock.h"
#include "core/Locale.h"
#include "core/Version.h"
#include "host/HostShell.h"
#include "ui/Canvas.h"
#include "ui/Theme.h"
#include "ui/Ui.h"

namespace orbit {
namespace {

// The four cut texts the Host Settings page had since R4.3 were fixed in R9.0: none is accepted any more.
bool PreExistingTruncation(const std::wstring&) { return false; }

struct LangScope {
    Language prev = CurrentLanguage();
    explicit LangScope(Language l) { SetCurrentLanguage(l); }
    ~LangScope() { SetCurrentLanguage(prev); }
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
    std::wstring clip;

    Rig(int width, int height) : w(width), h(height) {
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
        ui.setClipboard = [this](std::wstring_view s) { clip = s; };
    }
    [[nodiscard]] bool Ok() const { return dc != nullptr; }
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
    [[nodiscard]] std::optional<ui::Rect> Find(std::wstring_view name) const {
        for (const auto& e : ui.Elements()) {
            if (e.name == name) return e.rect;
        }
        return std::nullopt;
    }
    void Click(const std::function<void(ui::Ui&)>& draw, std::wstring_view name) {
        Frame(draw);
        Frame(draw);
        const auto r = Find(name);
        ASSERT_TRUE(r.has_value()) << std::string(name.begin(), name.end());
        ui::InputEvent mv, down, up;
        mv.type = ui::InputEvent::Type::MouseMove;
        mv.x = down.x = up.x = r->x + r->w / 2;
        mv.y = down.y = up.y = r->y + r->h / 2;
        down.type = ui::InputEvent::Type::MouseDown;
        up.type = ui::InputEvent::Type::MouseUp;
        Frame(draw, {mv});
        Frame(draw, {down});
        Frame(draw, {up});
        Frame(draw);
        Frame(draw);
    }
};

}  // namespace

TEST(R80Version, BuildLabel) { EXPECT_EQ(kBuildLabel.substr(0, 1), "R"); }  // exact label: R81Version

TEST(R80Ui, HostSettingsDirectSectionFitsAt1280x800And1920x1080) {
    LangScope lang(Language::PortugueseBr);
    for (auto [w, h] : {std::pair{1280, 800}, std::pair{1920, 1080}}) {
        Rig r(w, h);
        ASSERT_TRUE(r.Ok());
        client::ClientSettings appearance;
        HostConfig draft;
        host::HostShell shell(appearance, draft);
        shell.Navigate(host::HostPage::Settings);
        host::HostModel m;
        m.config = draft;
        m.phase = host::ServerPhase::Listening;
        host::HostActions out;
        auto draw = [&](ui::Ui& u) {
            out = {};
            shell.Draw(u, m, out);
        };
        for (int i = 0; i < 4; ++i) r.Frame(draw);
        for (const auto& s : r.truncated) if (!PreExistingTruncation(s)) ADD_FAILURE() << w << "x" << h << " truncated: " << std::string(s.begin(), s.end());
        // The section is at the bottom of the scrolling page: scroll to it with the wheel.
        for (int i = 0; i < 12; ++i) {
            ui::InputEvent wheel;
            wheel.type = ui::InputEvent::Type::Wheel;
            wheel.x = static_cast<float>(w) / 2;
            wheel.y = static_cast<float>(h) / 2;
            wheel.wheel = -3;
            r.Frame(draw, {wheel});
        }
        for (int i = 0; i < 3; ++i) r.Frame(draw);
        for (const auto& s : r.truncated) if (!PreExistingTruncation(s)) ADD_FAILURE() << w << "x" << h << " truncated after scroll: " << std::string(s.begin(), s.end());
        EXPECT_TRUE(r.Find(L"Gerar código P2P").has_value()) << w << "x" << h;
        EXPECT_TRUE(r.Find(L"Código P2P").has_value());
        EXPECT_TRUE(r.Find(L"URL de sinalização").has_value());
    }
}

TEST(R80Ui, HostGenerateButtonRaisesActionOnlyWhileHosting) {
    LangScope lang(Language::PortugueseBr);
    Rig r(1920, 1080);
    ASSERT_TRUE(r.Ok());
    client::ClientSettings appearance;
    HostConfig draft;
    host::HostShell shell(appearance, draft);
    shell.Navigate(host::HostPage::Settings);
    host::HostModel m;
    m.config = draft;
    m.phase = host::ServerPhase::Listening;
    host::HostActions out;
    bool generated = false;
    auto draw = [&](ui::Ui& u) {
        out = {};
        shell.Draw(u, m, out);
        generated = generated || out.directGenerate;
    };
    for (int i = 0; i < 12; ++i) {
        ui::InputEvent wheel;
        wheel.type = ui::InputEvent::Type::Wheel;
        wheel.x = 900;
        wheel.y = 500;
        wheel.wheel = -3;
        r.Frame(draw, {wheel});
    }
    r.Click(draw, L"Gerar código P2P");
    EXPECT_TRUE(generated);
    // Stopped: the button is disabled and nothing is raised.
    generated = false;
    m.phase = host::ServerPhase::Stopped;
    r.Click(draw, L"Gerar código P2P");
    EXPECT_FALSE(generated);
}

TEST(R80Ui, ClientDirectModeShowsFieldsWithoutClippingAt1280x800And1920x1080) {
    LangScope lang(Language::PortugueseBr);
    for (auto [w, h] : {std::pair{1280, 800}, std::pair{1920, 1080}}) {
        Rig r(w, h);
        ASSERT_TRUE(r.Ok());
        client::ClientSettings settings;
        client::ClientShell shell(settings);
        client::ShellModel model;
        model.phase = client::ConnPhase::Idle;
        client::ShellActions out;
        auto draw = [&](ui::Ui& u) {
            out = {};
            shell.Draw(u, model, out);
        };
        for (int i = 0; i < 3; ++i) r.Frame(draw);
        const auto baseline = r.truncated;  // what the classic form already truncates (R4.2 buttons); R8.0 may add nothing
        r.Click(draw, L"Avançado (endereço manual)");
        r.Click(draw, L"Modo de conexão: Direto P2P (sem VPN)");
        for (int i = 0; i < 3; ++i) r.Frame(draw);
        for (const auto& s : r.truncated) {
            if (std::find(baseline.begin(), baseline.end(), s) == baseline.end()) ADD_FAILURE() << w << "x" << h << " truncated: " << std::string(s.begin(), s.end());
        }
        EXPECT_TRUE(r.Find(L"Código P2P do Host").has_value()) << w << "x" << h;
        EXPECT_TRUE(r.Find(L"URL de sinalização").has_value());
        EXPECT_TRUE(r.Find(L"Resposta P2P").has_value());
    }
}

TEST(R80Report, DirectP2pFieldsInHostRowsStatusAndClientDiagnostics) {
    LangScope lang(Language::PortugueseBr);
    host::HostModel m;
    m.directP2p = true;
    m.udpPayloadBudget = 1380;
    m.natType = "Cone NAT";
    bool found = false;
    for (const auto& [k, v] : host::HostNetworkRows(m)) {
        if (v.find(L"Direct-P2P UDP-GCM") != std::wstring::npos && v.find(L"1380 B") != std::wstring::npos && v.find(L"Cone NAT") != std::wstring::npos) found = true;
    }
    EXPECT_TRUE(found);
    m.directP2p = false;
    for (const auto& [k, v] : host::HostNetworkRows(m)) EXPECT_EQ(v.find(L"Direct-P2P"), std::wstring::npos);

    net::DirectView v;
    v.state = net::DirectState::Connected;
    v.nat = net::NatMapping::EndpointDependent;
    v.payloadBudget = 1164;
    v.token = "OSO1-SEGREDO";
    const auto text = host::DirectP2pStatusText(v);
    EXPECT_NE(text.find(L"MTU 1164 B"), std::wstring::npos);
    EXPECT_NE(text.find(L"NAT simétrico"), std::wstring::npos);
    EXPECT_EQ(text.find(L"OSO1"), std::wstring::npos);  // the status line never repeats the token
    v.state = net::DirectState::Idle;
    EXPECT_EQ(host::DirectP2pStatusText(v), L"Inativo");

    client::ShellModel cm;
    cm.metrics.valid = true;
    cm.metrics.udpPayloadBudget = 1380;
    cm.metrics.natType = "Cone NAT";
    cm.metrics.transport = "Direct-P2P UDP-GCM · MTU 1380 B · Cone NAT";
    const auto report = client::ClientShell::BuildDiagnosticsText(cm);
    EXPECT_NE(report.find(L"udpPayloadBudget=1380 B"), std::wstring::npos);
    EXPECT_NE(report.find(L"Direct-P2P UDP-GCM"), std::wstring::npos);
    EXPECT_NE(report.find(L"Cone NAT"), std::wstring::npos);
    EXPECT_EQ(report.find(L"OSO1"), std::wstring::npos);
}

TEST(R80Config, RendezvousUrlRoundTripAndValidation) {
    HostConfig c;
    ASSERT_TRUE(ApplyHostSetting(c, "rendezvous_url", "https://orbitstream-rendezvous.example.workers.dev").has_value());
    EXPECT_TRUE(c.Validate().has_value());
    EXPECT_EQ(c.rendezvousUrl, "https://orbitstream-rendezvous.example.workers.dev");
    c.rendezvousUrl = "ftp://x";
    EXPECT_FALSE(c.Validate().has_value());
    c.rendezvousUrl = std::string(300, 'a');
    EXPECT_FALSE(c.Validate().has_value());
    c.rendezvousUrl.clear();
    EXPECT_TRUE(c.Validate().has_value());
}

}  // namespace orbit

namespace orbit {
namespace {

// Longest possible tokens (6 candidates each).
std::string MaxOffer() {
    net::DirectOffer o;
    o.fingerprint.fill(0xAB);
    o.nonce.fill(0xCD);
    for (std::uint16_t i = 0; i < 6; ++i) o.candidates.push_back({0xC0A80001u + i, static_cast<std::uint16_t>(50000 + i)});
    return net::EncodeOfferToken(o);
}
std::string MaxAnswer() {
    net::DirectAnswer a;
    a.nonceTag.fill(0x5A);
    for (std::uint16_t i = 0; i < 6; ++i) a.candidates.push_back({0x0A000001u + i, static_cast<std::uint16_t>(40000 + i)});
    return net::EncodeAnswerToken(a);
}
std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }
std::wstring ValueOf(const Rig& r, std::wstring_view name) {
    for (const auto& e : r.ui.Elements()) {
        if (e.name == name) return e.value;
    }
    return L"<missing>";
}
// Clipboard content as it really arrives: quoted, line-wrapped, with a chat message around it.
std::wstring Noisy(const std::string& t) {
    return L"  Segue o código:\r\n\"" + Wide(t.substr(0, 40)) + L"\r\n " + Wide(t.substr(40)) + L"\"\r\nobrigado\r\n";
}
void PressCtrlV(Rig& r, const std::function<void(ui::Ui&)>& draw) {
    ui::InputEvent k;
    k.type = ui::InputEvent::Type::KeyDown;
    k.vk = 'V';
    k.ctrl = true;
    r.Frame(draw, {k});
    r.Frame(draw);
    r.Frame(draw);
}

}  // namespace

TEST(R80Paste, NormalizeKeepsFullTokensAndTrimsEverythingElse) {
    const std::string offer = MaxOffer(), answer = MaxAnswer();
    for (const auto& t : {offer, answer}) {
        EXPECT_EQ(net::NormalizePastedP2p(t), t);
        EXPECT_EQ(net::NormalizePastedP2p("\r\n  " + t + "  \r\n"), t);
        EXPECT_EQ(net::NormalizePastedP2p("cole isto: \"" + t + "\" valeu"), t);
        EXPECT_EQ(net::NormalizePastedP2p(t.substr(0, 30) + "\r\n" + t.substr(30) + "\nobrigado"), t);
    }
    EXPECT_EQ(net::NormalizePastedP2p("  K7M2QX9A\r\n"), "K7M2QX9A");
    EXPECT_EQ(net::NormalizePastedP2p(" https://x.workers.dev\n"), "https://x.workers.dev");
    EXPECT_EQ(net::NormalizePastedP2p(" \r\n "), "");
}

TEST(R80Paste, HostAnswerFieldTakesTheFullTokenFromButtonAndCtrlV) {
    LangScope lang(Language::PortugueseBr);
    const std::string answer = MaxAnswer();
    for (bool button : {true, false}) {
        Rig r(1280, 800);
        ASSERT_TRUE(r.Ok());
        client::ClientSettings appearance;
        HostConfig draft;
        host::HostShell shell(appearance, draft);
        shell.Navigate(host::HostPage::Settings);
        host::HostModel m;
        m.config = draft;
        m.phase = host::ServerPhase::Listening;
        m.direct.state = net::DirectState::WaitingPeer;
        std::optional<std::string> sent;
        auto draw = [&](ui::Ui& u) {
            host::HostActions out;
            shell.Draw(u, m, out);
            if (out.directAnswer) sent = out.directAnswer;
        };
        r.ui.getClipboard = [&] { return Noisy(answer); };
        for (int i = 0; i < 14; ++i) {
            ui::InputEvent wheel;
            wheel.type = ui::InputEvent::Type::Wheel;
            wheel.x = 640;
            wheel.y = 400;
            wheel.wheel = -3;
            r.Frame(draw, {wheel});
        }
        if (button) {
            r.Click(draw, L"Colar");
        } else {
            r.Click(draw, L"Resposta do Cliente");
            PressCtrlV(r, draw);
        }
        EXPECT_EQ(ValueOf(r, L"Resposta do Cliente"), Wide(answer)) << (button ? "button" : "ctrl+v");
        r.Click(draw, L"Conectar");
        ASSERT_TRUE(sent.has_value());
        EXPECT_EQ(*sent, answer);
        EXPECT_TRUE(net::DecodeAnswerToken(*sent).has_value());
    }
}

TEST(R80Paste, ClientOfferFieldTakesTheFullTokenAndSendsIt) {
    LangScope lang(Language::PortugueseBr);
    const std::string offer = MaxOffer();
    for (bool button : {true, false}) {
        Rig r(1280, 800);
        ASSERT_TRUE(r.Ok());
        client::ClientSettings settings;
        client::ClientShell shell(settings);
        client::ShellModel model;
        model.phase = client::ConnPhase::Idle;
        std::optional<client::ConnectRequest> sent;
        auto draw = [&](ui::Ui& u) {
            client::ShellActions out;
            shell.Draw(u, model, out);
            if (out.connect) sent = out.connect;
        };
        r.ui.getClipboard = [&] { return Noisy(offer); };
        r.Frame(draw);
        r.Click(draw, L"Avançado (endereço manual)");
        r.Click(draw, L"Modo de conexão: Direto P2P (sem VPN)");
        if (button) {
            r.Click(draw, L"Colar");
        } else {
            r.Click(draw, L"Código P2P do Host");
            PressCtrlV(r, draw);
        }
        EXPECT_EQ(ValueOf(r, L"Código P2P do Host"), Wide(offer)) << (button ? "button" : "ctrl+v");
        r.Click(draw, L"Conectar");
        ASSERT_TRUE(sent.has_value());
        EXPECT_TRUE(sent->direct);
        EXPECT_EQ(sent->p2pOffer, offer);
    }
}

}  // namespace orbit

// ---- R8.1 Stage 3: saved Direct-P2P cards and the waiting countdown --------------------------------------------------
namespace orbit {

TEST(R81P2pUi, SavedCardIsOneClickInModeBAndOpensTheFormInModeA) {
    LangScope lang(Language::PortugueseBr);
    for (auto [w, h] : {std::pair{1280, 800}, std::pair{1920, 1080}}) {
        for (bool modeB : {true, false}) {
            Rig r(w, h);
            ASSERT_TRUE(r.Ok());
            client::ClientSettings settings;
            client::ClientShell shell(settings);
            shell.Navigate(client::Page::Computers);
            client::ShellModel model;
            client::HostView v;
            v.address = "p2p-0123456789abcdef";
            v.port = 47900;
            v.name = L"PC do quarto";
            v.paired = true;
            v.fingerprintHex = std::string(64, 'a');
            v.direct = true;
            if (modeB) {
                v.rendezvousUrl = "https://x.workers.dev";
                v.room = "ABCDEFGH2345";
            }
            model.hosts.push_back(v);
            std::optional<client::ConnectRequest> sent;
            auto draw = [&](ui::Ui& u) {
                client::ShellActions out;
                shell.Draw(u, model, out);
                if (out.connect) sent = out.connect;
            };
            r.Frame(draw);
            r.Frame(draw);
            EXPECT_TRUE(r.truncated.empty()) << w << " " << platform::WideToUtf8(r.truncated.front());
            r.Click(draw, L"Conectar");
            ASSERT_EQ(sent.has_value(), modeB);
            if (modeB) {
                EXPECT_TRUE(sent->direct);
                EXPECT_EQ(sent->p2pOffer, "ABCDEFGH2345");
                EXPECT_EQ(sent->p2pUrl, "https://x.workers.dev");
                EXPECT_EQ(sent->fingerprint, v.fingerprintHex);
                EXPECT_TRUE(sent->code.empty());
            } else {
                r.Frame(draw);
                EXPECT_TRUE(r.Find(L"Código P2P do Host").has_value());  // ready for a new code
            }
            // The countdown fits in the form.
            model.phase = client::ConnPhase::Connecting;
            model.p2p.state = net::DirectState::Punching;
            model.p2p.deadlineUs = NowUs() + 272'000'000;
            r.Frame(draw);
            r.Frame(draw);
            EXPECT_TRUE(r.truncated.empty()) << w << " " << platform::WideToUtf8(r.truncated.front());
        }
    }
    net::DirectView d;
    d.state = net::DirectState::Punching;
    d.deadlineUs = 272'000'000;
    EXPECT_NE(client::ClientP2pStatusText(d, 0).find(L"4:32"), std::wstring::npos);
    d.state = net::DirectState::Connected;
    EXPECT_TRUE(client::ClientP2pStatusText(d, 0).empty());
}

}  // namespace orbit
