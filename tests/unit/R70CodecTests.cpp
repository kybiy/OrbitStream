// R7.0 Stage 3: H.264 / HEVC / AV1 auto-negotiation (CPU side; the NVENC side is tests/gpu/GpuCodecTests.cpp).
#include "LoopbackHarness.h"

#include <d2d1_1.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "client/ClientSettings.h"
#include "client/ClientShell.h"
#include "core/CodecNegotiation.h"
#include "core/Locale.h"
#include "core/Version.h"
#include "network/VideoQueue.h"
#include "ui/Canvas.h"
#include "ui/Theme.h"
#include "ui/Ui.h"

namespace orbit {
using namespace std::chrono_literals;
using namespace orbit::testing;

namespace {
constexpr std::uint8_t kAll = kCodecMaskAll;
constexpr std::uint8_t kH264 = kCodecMaskH264;
constexpr std::uint8_t kHevc = kCodecMaskH264 | kCodecMaskHevc;
}  // namespace

// ---- selection rules ---------------------------------------------------------------------------------------

TEST(R70CodecNegotiation, AutoPicksBestMutualCodec) {
    struct Row { std::uint8_t host, client; VideoCodec want; };
    const Row rows[] = {
        {kAll, kAll, VideoCodec::AV1},   // RTX 40/50 Host + AV1-capable Client
        {kAll, kHevc, VideoCodec::HEVC},
        {kAll, kH264, VideoCodec::H264},  // i5-3470 / HD 2500 Client
        {kHevc, kAll, VideoCodec::HEVC},  // Turing/Ampere Host (no AV1 NVENC)
        {kH264, kAll, VideoCodec::H264},
        {0, 0, VideoCodec::H264},         // masks never drop the H.264 baseline
        {kCodecMaskAv1, kCodecMaskAv1, VideoCodec::AV1},
    };
    for (const auto& r : rows) {
        const auto c = SelectCodec(r.host, r.client, CodecPreference::Auto);
        EXPECT_EQ(c.codec, r.want) << "host " << int(r.host) << " client " << int(r.client);
        EXPECT_FALSE(c.overrideFellBack);
    }
}

TEST(R70CodecNegotiation, I5_3470ClientAlwaysGetsH264) {
    // HD Graphics 2500: DXVA H.264 only -> the Client advertises H.264 only, whatever the setting says.
    for (auto pref : {CodecPreference::Auto, CodecPreference::H264, CodecPreference::HEVC, CodecPreference::AV1}) {
        EXPECT_EQ(SelectCodec(kAll, kH264, pref).codec, VideoCodec::H264);
    }
    const auto hevc = SelectCodec(kAll, kH264, CodecPreference::HEVC);
    EXPECT_TRUE(hevc.overrideFellBack);
    EXPECT_NE(hevc.reason.find("Client has no hardware decoder"), std::string::npos);
}

TEST(R70CodecNegotiation, ExplicitOverrideFallsBackToH264WithReason) {
    auto c = SelectCodec(kHevc, kAll, CodecPreference::AV1);  // Host GPU lacks AV1 NVENC
    EXPECT_EQ(c.codec, VideoCodec::H264);  // explicit choice -> H.264, not the "next best"
    EXPECT_TRUE(c.overrideFellBack);
    EXPECT_NE(c.reason.find("cannot encode"), std::string::npos);
    c = SelectCodec(kAll, kAll, CodecPreference::HEVC);
    EXPECT_EQ(c.codec, VideoCodec::HEVC);
    EXPECT_FALSE(c.overrideFellBack);
    EXPECT_EQ(SelectCodec(kAll, kAll, CodecPreference::H264).codec, VideoCodec::H264);
    EXPECT_EQ(CodecPathLabel(VideoCodec::H264, false), "H.264 (NVENC -> DXVA)");
    EXPECT_EQ(CodecPathLabel(VideoCodec::AV1, false), "AV1 (NVENC -> DXVA)");
    EXPECT_EQ(CodecMaskText(kAll), "H.264/HEVC/AV1");
}

// ---- wire format -------------------------------------------------------------------------------------------

TEST(R70CodecProtocol, CodecCapsAndStreamConfigCodecs) {
    EXPECT_FALSE(net::IsKnownType(24));  // protocol boundary unchanged
    EXPECT_TRUE(net::IsKnownType(static_cast<std::uint8_t>(net::MessageType::CodecCaps)));
    const auto rt = net::DecodeCodecCaps(net::Encode(net::CodecCapsMsg{kAll, 2}));
    ASSERT_TRUE(rt.has_value());
    EXPECT_EQ(rt->mask, kAll);
    EXPECT_EQ(rt->preference, 2);
    EXPECT_FALSE(net::DecodeCodecCaps(std::vector<std::uint8_t>{8, 0}).has_value());   // unknown codec bit
    EXPECT_FALSE(net::DecodeCodecCaps(std::vector<std::uint8_t>{7, 4}).has_value());   // unknown preference
    EXPECT_FALSE(net::DecodeCodecCaps(std::vector<std::uint8_t>{7}).has_value());      // truncated
    EXPECT_FALSE(net::DecodeCodecCaps(std::vector<std::uint8_t>{7, 0, 0}).has_value());  // trailing bytes
    for (std::uint8_t codec : {1, 2, 3}) {
        net::StreamConfigMsg sc;
        sc.codec = codec;
        sc.width = 1920;
        sc.height = 1080;
        sc.fps = 60;
        sc.bitrateKbps = 15000;
        const auto d = net::DecodeStreamConfig(net::Encode(sc));
        ASSERT_TRUE(d.has_value()) << int(codec);
        EXPECT_EQ(d->codec, codec);
    }
    net::StreamConfigMsg bad;
    bad.codec = 4;
    bad.width = 1920;
    bad.height = 1080;
    bad.fps = 60;
    EXPECT_FALSE(net::DecodeStreamConfig(net::Encode(bad)).has_value());
    // An R7.0 Client's preferences stay valid for a pre-R7.0 Host: H.264 codec field, flag bit only.
    net::ClientPreferencesMsg p;
    p.preferredCodec = 1;
    p.requestedBitrateKbps = 15000;
    p.flags = net::kPrefFlagUdpMedia | net::kPrefFlagCodecCaps;
    const auto dp = net::DecodeClientPreferences(net::Encode(p));
    ASSERT_TRUE(dp.has_value());
    EXPECT_EQ(dp->preferredCodec, 1);
}

// ---- loopback handshake ------------------------------------------------------------------------------------

// R7.0 Host + R7.0 Client: the Host answers the flag with its NVENC mask, the Client replies with its HARDWARE
// decode mask; the launch resolves to the best mutual codec. Then a legacy Client on the same Host: no CodecCaps
// is ever sent to it, and it gets H.264.
TEST(R70CodecLoopback, HandshakeNegotiatesAndLegacyClientStaysH264) {
    DataDirSandbox sandbox("r70-codec");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47975);
    h.closeDelay = 50ms;
    h.server->SetHostEncodeMask(kAll);  // RTX 5070-like
    h.coord->SetHostEncodeMask(kAll);
    ASSERT_TRUE(h.server->Start().has_value());
    {
        Peer c;
        std::atomic<int> hostMask{-1};
        c.onOther = [&](const net::Message& m) {
            if (m.header.type != net::MessageType::CodecCaps) return;
            if (auto cc = net::DecodeCodecCaps(m.payload)) {
                hostMask = cc->mask;
                (void)c.ch->Send(net::MessageType::CodecCaps, net::Encode(net::CodecCapsMsg{kHevc, 0}));  // HEVC-capable PC, Auto
            }
        };
        ASSERT_TRUE(c.Connect(h, "r70-codec"));
        ASSERT_TRUE(c.SendPrefs(net::kPrefFlagCodecCaps));
        ASSERT_TRUE(WaitFor([&] { return hostMask.load() == kAll; }, 3000));
        ASSERT_TRUE(WaitFor([&] { return h.coord->ResolveLaunchCodec().codec == VideoCodec::HEVC; }, 3000));
        c.Close(true);
        EXPECT_TRUE(BackToListening(h));
    }
    EXPECT_EQ(h.coord->ResolveLaunchCodec().codec, VideoCodec::H264);  // caps are per session
    {
        Peer legacy;
        std::atomic<int> codecMsgs{0};
        legacy.onOther = [&](const net::Message& m) { codecMsgs += m.header.type == net::MessageType::CodecCaps ? 1 : 0; };
        ASSERT_TRUE(legacy.Connect(h, "r60-client"));
        ASSERT_TRUE(legacy.SendPrefs(net::kPrefFlagUdpMedia));  // no kPrefFlagCodecCaps
        std::this_thread::sleep_for(400ms);
        EXPECT_EQ(codecMsgs.load(), 0);
        EXPECT_EQ(h.coord->ResolveLaunchCodec().codec, VideoCodec::H264);
        EXPECT_FALSE(legacy.closed.load());  // the session is healthy
        legacy.Close(true);
        EXPECT_TRUE(BackToListening(h));
    }
}

// The media path is codec-agnostic (opaque access units + keyframe flag): a negotiated session streams over
// UDP-GCM with 3 % receive loss and FEC/NACK keeps the frames intact.
TEST(R70CodecLoopback, NegotiatedSessionStreamsOverLossyUdp) {
    DataDirSandbox sandbox("r70-codec-udp");
    net::WinsockScope wsa;
    ASSERT_TRUE(wsa.Ok());
    CoordHost h(47976);
    h.closeDelay = 50ms;
    h.server->SetHostEncodeMask(kAll);
    h.coord->SetHostEncodeMask(kAll);
    ASSERT_TRUE(h.server->Start().has_value());
    Peer c;
    std::atomic<bool> replied{false};
    c.onOther = [&](const net::Message& m) {
        if (m.header.type == net::MessageType::CodecCaps && net::DecodeCodecCaps(m.payload)) {
            (void)c.ch->Send(net::MessageType::CodecCaps, net::Encode(net::CodecCapsMsg{kAll, 0}));
            replied = true;
        }
    };
    ASSERT_TRUE(c.Connect(h, "r70-codec-udp"));
    ASSERT_TRUE(c.ActivateUdp(h, net::kPrefFlagCodecCaps));
    ASSERT_TRUE(WaitFor([&] { return replied.load() && h.coord->ResolveLaunchCodec().codec == VideoCodec::AV1; }, 3000));
    ASSERT_TRUE(c.Launch());
    c.udpc->TestImpairment().lossPerMille = 30;
    const int before = c.delivered.load();
    ASSERT_TRUE(WaitFor([&] { return c.delivered.load() > before + 60; }, 8000));
    const auto st = h.server->Stats();
    EXPECT_EQ(st.transport, net::UdpTransportState::UdpActive);
    EXPECT_GE(c.keyDelivered.load(), 1);
    // UdpMediaClient only ever delivers complete, authenticated access units (never partial or corrupt).
    c.udpc->TestImpairment().lossPerMille = 0;
    c.Close(true);
    EXPECT_TRUE(BackToListening(h));
}

// ---- queue / keyframe gate with HEVC and AV1 access units --------------------------------------------------

TEST(R70CodecQueue, HevcAndAv1AccessUnitsKeepStrictDecodeOrder) {
    // HEVC IDR (VPS/SPS/PPS/IDR_W_RADL) and AV1 key frame (temporal delimiter + sequence header OBU) are opaque
    // payloads to the queue: the same strict IDR -> P ordering applies.
    const std::vector<std::uint8_t> hevcIdr{0, 0, 0, 1, 0x40, 1, 0, 0, 0, 1, 0x42, 1, 0, 0, 0, 1, 0x44, 1, 0, 0, 0, 1, 0x26, 1};
    const std::vector<std::uint8_t> av1Key{0x12, 0x00, 0x0A, 0x0B, 0, 0, 0, 0x24, 0xC4, 0xFF, 0xDF, 0x00, 0x68, 0x02};
    for (const auto& idr : {hevcIdr, av1Key}) {
        net::CodecAwareVideoQueue<std::vector<std::uint8_t>> q;
        const std::int64_t t = NowUs();
        (void)q.Offer(idr, true, t);
        (void)q.Offer(std::vector<std::uint8_t>(64, 1), false, t + 100);
        (void)q.Offer(std::vector<std::uint8_t>(64, 2), false, t + 200);
        net::VideoQueuePopResult meta;
        // Strict decode order, exactly as for H.264: keyframe first, then its dependent frames.
        auto e = q.TryPopFresh(t + 300, meta);
        ASSERT_TRUE(e.has_value());
        EXPECT_TRUE(e->keyframe);
        EXPECT_EQ(e->payload, idr);
        for (std::uint8_t v : {1, 2}) {
            e = q.TryPopFresh(t + 400, meta);
            ASSERT_TRUE(e.has_value());
            EXPECT_FALSE(e->keyframe);
            EXPECT_EQ(e->payload.front(), v);
        }
        EXPECT_FALSE(q.TryPopFresh(t + 500, meta).has_value());
    }
}

// ---- settings ----------------------------------------------------------------------------------------------

TEST(R70CodecSettings, CodecPreferencePersistsAndDefaultsToAuto) {
    EXPECT_EQ(client::ClientSettings{}.codecPreference, CodecPreference::Auto);
    for (auto [key, v] : {std::pair{"auto", CodecPreference::Auto}, std::pair{"h264", CodecPreference::H264},
                          std::pair{"hevc", CodecPreference::HEVC}, std::pair{"av1", CodecPreference::AV1}}) {
        const auto s = client::ParseSettings(std::string("video_codec = ") + key + "\n");
        EXPECT_EQ(s.codecPreference, v) << key;
        EXPECT_NE(client::SerializeSettings(s).find(std::string("video_codec = ") + key), std::string::npos);
    }
    EXPECT_EQ(client::ParseSettings("video_codec = vp9\n").codecPreference, CodecPreference::Auto);
    // The selector never changes what goes to a pre-R7.0 Host: the flag only.
    EXPECT_EQ(client::PreferenceFlags(client::ClientSettings{}) & net::kPrefFlagCodecCaps, 0);
}

TEST(R70CodecSettings, SelectorFitsInPortugueseAt1280x800And1920x1080) {
    const Language prev = CurrentLanguage();
    SetCurrentLanguage(Language::PortugueseBr);
    for (auto [w, h] : {std::pair{1280, 800}, std::pair{1920, 1080}}) {
        (void)::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
        ASSERT_TRUE(SUCCEEDED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))));
        Microsoft::WRL::ComPtr<IWICBitmap> bmp;
        ASSERT_TRUE(SUCCEEDED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp)));
        Microsoft::WRL::ComPtr<ID2D1Factory1> f;
        ASSERT_TRUE(SUCCEEDED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, f.GetAddressOf())));
        Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        ASSERT_TRUE(SUCCEEDED(f->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt)));
        Microsoft::WRL::ComPtr<ID2D1DeviceContext> dc;
        ASSERT_TRUE(SUCCEEDED(rt.As(&dc)));
        ui::Canvas canvas;
        ui::Ui ui(canvas);
        client::ClientSettings settings;
        client::ClientShell shell(settings);
        shell.Navigate(client::Page::Settings);
        const client::ShellModel model;
        std::vector<std::wstring> truncated;
        bool sawCodec = false;
        std::int64_t t = 1'000'000;
        // Scroll through the whole page so every row is laid out on screen at least once.
        for (int frame = 0; frame < 40; ++frame) {
            std::vector<ui::InputEvent> ev;
            if (frame > 1) {
                ui::InputEvent wheel;
                wheel.type = ui::InputEvent::Type::Wheel;
                wheel.x = w / 2.0f;
                wheel.y = h / 2.0f;
                wheel.wheel = -1.0f;
                ev.push_back(wheel);
            }
            client::ShellActions out;
            dc->BeginDraw();
            canvas.Begin(dc.Get());
            ui.BeginFrame({{static_cast<float>(w), static_cast<float>(h)}, ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Teal), t, true}, ev);
            shell.Draw(ui, model, out);
            ui.EndFrame();
            for (const auto& tt : canvas.Truncated()) truncated.push_back(tt.full);
            canvas.End();
            (void)dc->EndDraw();
            t += 50'000;
            for (const auto& e : ui.Elements()) sawCodec |= e.name == L"Codec de vídeo: HEVC (H.265)" && e.visible.w > 0;
        }
        EXPECT_TRUE(sawCodec) << w << "x" << h << ": codec selector never on screen";
        for (const auto& s : truncated) {
            if (s.find(L"codec") != std::wstring::npos || s.find(L"Codec") != std::wstring::npos || s == L"HEVC (H.265)" ||
                s == L"Automático" || s == L"AV1" || s == L"H.264") {
                ADD_FAILURE() << w << "x" << h << " truncated: " << std::string(s.begin(), s.end());
            }
        }
    }
    SetCurrentLanguage(prev);
}

TEST(R70Version, BuildLabel) { EXPECT_EQ(kBuildLabel.substr(0, 1), "R"); }  // exact label: R80Version

}  // namespace orbit
