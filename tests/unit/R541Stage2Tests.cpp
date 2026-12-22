// R5.4.1 Stage 2: hover tooltips for ellipsized text, report after the session ended, per-session KeyReq, build label.
#include <gtest/gtest.h>
#include <windows.h>
#include <d2d1_1.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <string>
#include <vector>

#include "client/ClientSettings.h"
#include "client/ClientShell.h"
#include "core/Locale.h"
#include "core/Version.h"
#include "ui/Canvas.h"
#include "ui/Theme.h"
#include "ui/Tooltip.h"
#include "ui/Ui.h"

#pragma comment(lib, "windowscodecs.lib")

using namespace orbit;
using Microsoft::WRL::ComPtr;

namespace {

// A real (software) Direct2D target backed by a WIC bitmap: text layout and trimming run exactly as on screen.
struct OffscreenTarget {
    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> rt;
    ComPtr<ID2D1DeviceContext> dc;
    bool Init(int w, int h) {
        (void)::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ComPtr<IWICImagingFactory> wic;
        if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
        if (FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return false;
        ComPtr<ID2D1Factory1> f;
        if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, f.GetAddressOf()))) return false;
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        if (FAILED(f->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return false;
        return SUCCEEDED(rt.As(&dc));
    }
};

ui::TruncatedText Tt(ui::Rect r, std::wstring s, std::size_t order = 0) { return {r, r, std::move(s), order}; }

bool Inside(const ui::Rect& in, const ui::Size& vp, float margin) {
    return in.x >= margin - 0.01f && in.y >= margin - 0.01f && in.x + in.w <= vp.w - margin + 0.01f && in.y + in.h <= vp.h - margin + 0.01f;
}

}  // namespace

TEST(R541Tooltip, TruncationDetection) {
    EXPECT_TRUE(ui::IsTextTruncated(300.0f, 18.0f, 200.0f, 22.0f, false));
    EXPECT_FALSE(ui::IsTextTruncated(200.3f, 18.0f, 200.0f, 22.0f, false));  // rounding slack
    EXPECT_FALSE(ui::IsTextTruncated(120.0f, 18.0f, 200.0f, 22.0f, false));
    EXPECT_TRUE(ui::IsTextTruncated(200.0f, 54.0f, 200.0f, 36.0f, true));    // wrapped: three lines in a two-line box
    EXPECT_FALSE(ui::IsTextTruncated(999.0f, 36.0f, 200.0f, 36.0f, true));   // wrapped text is judged by height only
}

TEST(R541Tooltip, HitTestPicksTopmostVisibleTextAndRespectsCovers) {
    std::vector<ui::TruncatedText> texts;
    texts.push_back(Tt({10, 10, 200, 20}, L"under", 1));
    texts.push_back(Tt({10, 10, 100, 20}, L"over", 5));
    auto scrolled = Tt({10, 100, 200, 20}, L"scrolled out", 6);
    scrolled.visible = {};  // clipped away by its scroll viewport
    texts.push_back(scrolled);
    auto partly = Tt({10, 200, 200, 20}, L"partly visible", 7);
    partly.visible = {10, 200, 200, 8};
    texts.push_back(partly);

    const auto* a = ui::TruncatedTextAt(texts, {50, 15});
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(a->full, L"over");  // drawn later = on top
    const auto* b = ui::TruncatedTextAt(texts, {150, 15});
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(b->full, L"under");
    EXPECT_EQ(ui::TruncatedTextAt(texts, {50, 110}), nullptr);  // invisible part of a scroll area
    ASSERT_NE(ui::TruncatedTextAt(texts, {50, 204}), nullptr);
    EXPECT_EQ(ui::TruncatedTextAt(texts, {50, 215}), nullptr);  // outside the visible slice
    EXPECT_EQ(ui::TruncatedTextAt(texts, {500, 500}), nullptr);
    // A modal backdrop registered as element #5 covers texts drawn up to it, not the ones drawn on the dialog.
    EXPECT_EQ(ui::TruncatedTextAt(texts, {150, 15}, 5), nullptr);
    EXPECT_EQ(ui::TruncatedTextAt(texts, {50, 15}, 5), nullptr);
    EXPECT_EQ(ui::TruncatedTextAt(texts, {50, 15}, 4)->full, L"over");
}

TEST(R541Tooltip, PlacementStaysInsideTheWindow) {
    const ui::Size sizes[] = {{1280, 800}, {1920, 1080}, {1024, 768}, {320, 200}, {160, 90}};
    for (const auto& vp : sizes) {
        const ui::Point mice[] = {{5, 5}, {vp.w - 3, 10}, {vp.w / 2, vp.h - 4}, {vp.w - 1, vp.h - 1}};
        for (const auto& mouse : mice) {
            const ui::Rect anchor{std::max(0.0f, mouse.x - 40), std::max(0.0f, mouse.y - 10), 80, 20};
            for (const ui::Size content : {ui::Size{120, 30}, ui::Size{456, 52}, ui::Size{4000, 3000}}) {
                const ui::Rect r = ui::PlaceTooltip(content, anchor, mouse, vp, 8.0f);
                EXPECT_TRUE(Inside(r, vp, 8.0f)) << vp.w << "x" << vp.h << " mouse " << mouse.x << "," << mouse.y << " -> " << r.x << ","
                                                 << r.y << " " << r.w << "x" << r.h;
                EXPECT_LE(r.w, content.w + 0.01f);
                EXPECT_GT(r.w, 0.0f);
            }
        }
    }
    // Room below: directly under the hovered text; no room below: above it.
    const ui::Rect below = ui::PlaceTooltip({200, 40}, {100, 100, 150, 20}, {120, 110}, {1280, 800});
    EXPECT_FLOAT_EQ(below.y, 126.0f);
    const ui::Rect above = ui::PlaceTooltip({200, 40}, {100, 760, 150, 20}, {120, 770}, {1280, 800});
    EXPECT_FLOAT_EQ(above.y, 760.0f - 6.0f - 40.0f);
}

TEST(R541Tooltip, AppearsAfterDelayAndHidesOnLeaveClickScrollAndViewSwitch) {
    ui::TooltipTracker t;
    const std::vector<ui::TruncatedText> page{Tt({0, 0, 100, 20}, L"Solicitar adaptação de resolução do Host"), Tt({0, 40, 100, 20}, L"Outro")};
    int redraw = 0;
    std::int64_t now = 1'000'000;
    EXPECT_FALSE(t.Update(page, {10, 10}, true, false, now, SIZE_MAX, redraw));
    EXPECT_EQ(redraw, 300);  // asks for a frame when the delay elapses
    EXPECT_FALSE(t.Update(page, {12, 11}, true, false, now + 290'000, SIZE_MAX, redraw));
    EXPECT_GT(redraw, 0);
    auto shown = t.Update(page, {12, 11}, true, false, now + 300'000, SIZE_MAX, redraw);
    ASSERT_TRUE(shown);
    EXPECT_EQ(shown->full, L"Solicitar adaptação de resolução do Host");
    // Mouse leaves the window.
    EXPECT_FALSE(t.Update(page, {12, 11}, false, false, now + 310'000, SIZE_MAX, redraw));
    // Back over the text: a fresh delay.
    EXPECT_FALSE(t.Update(page, {12, 11}, true, false, now + 400'000, SIZE_MAX, redraw));
    ASSERT_TRUE(t.Update(page, {12, 11}, true, false, now + 700'000, SIZE_MAX, redraw));
    // Click (or wheel / key) hides it and it stays hidden while the mouse rests on the same text.
    EXPECT_FALSE(t.Update(page, {12, 11}, true, true, now + 710'000, SIZE_MAX, redraw));
    EXPECT_FALSE(t.Update(page, {12, 11}, true, false, now + 2'000'000, SIZE_MAX, redraw));
    // Moving to another truncated text starts over.
    EXPECT_FALSE(t.Update(page, {12, 50}, true, false, now + 2'100'000, SIZE_MAX, redraw));
    auto other = t.Update(page, {12, 50}, true, false, now + 2'400'000, SIZE_MAX, redraw);
    ASSERT_TRUE(other);
    EXPECT_EQ(other->full, L"Outro");
    // View switch: the text is no longer drawn.
    EXPECT_FALSE(t.Update({}, {12, 50}, true, false, now + 2'500'000, SIZE_MAX, redraw));
    // Hovering empty space.
    EXPECT_FALSE(t.Update(page, {500, 500}, true, false, now + 3'000'000, SIZE_MAX, redraw));
    EXPECT_EQ(redraw, 0);
}

TEST(R541Tooltip, CanvasRecordsOnlyTextCutWithAnEllipsis) {
    OffscreenTarget target;
    ASSERT_TRUE(target.Init(800, 400));
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    const std::wstring longText = L"AES-256-GCM; volta para TCP-TLS se bloqueado pela rede ou pelo firewall";
    const ui::TextStyle st{14};
    target.dc->BeginDraw();
    canvas.Begin(target.dc.Get());
    canvas.Text(longText, {10, 10, 120, 22}, st, {1, 1, 1, 1});        // cut: recorded
    canvas.Text(longText, {10, 40, 790, 22}, st, {1, 1, 1, 1});        // fits: not recorded
    ui::TextOptions noEllipsis;
    noEllipsis.ellipsis = false;
    canvas.Text(longText, {10, 70, 120, 22}, st, {1, 1, 1, 1}, noEllipsis);  // hard clip by design: not recorded
    canvas.Text(L"OK", {10, 100, 120, 22}, st, {1, 1, 1, 1});          // short string: not recorded
    canvas.PushClip({0, 0, 800, 135});
    canvas.Text(longText, {10, 130, 120, 22}, st, {1, 1, 1, 1});       // cut and half scrolled out
    canvas.PopClip();
    ui::TextOptions wrap;
    wrap.wrap = true;
    canvas.Text(longText, {10, 200, 120, 36}, st, {1, 1, 1, 1}, wrap); // wrapped into two lines that cannot hold it
    const auto rec = canvas.Truncated();
    canvas.End();
    ASSERT_TRUE(SUCCEEDED(target.dc->EndDraw()));

    ASSERT_EQ(rec.size(), 3u);
    for (const auto& t : rec) EXPECT_EQ(t.full, longText);
    EXPECT_FLOAT_EQ(rec[0].rect.y, 10.0f);
    EXPECT_FLOAT_EQ(rec[0].visible.h, 22.0f);
    EXPECT_FLOAT_EQ(rec[1].rect.y, 130.0f);
    EXPECT_FLOAT_EQ(rec[1].visible.h, 5.0f);  // clipped to the viewport
    EXPECT_FLOAT_EQ(rec[2].rect.y, 200.0f);
    // A new frame starts empty.
    target.dc->BeginDraw();
    canvas.Begin(target.dc.Get());
    EXPECT_TRUE(canvas.Truncated().empty());
    canvas.End();
    (void)target.dc->EndDraw();
}

TEST(R541Tooltip, SettingsRowsShowTheirFullTextOnHover) {
    const Language prev = CurrentLanguage();
    SetCurrentLanguage(Language::PortugueseBr);
    const ui::Palette pal = ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Teal);
    struct Case { int w, h; bool narrow; };
    const std::wstring reported[] = {L"Solicitar adaptação de resolução do Host", L"Reduz bitrate gradualmente em congestionamento",
                                     L"Exibe imediatamente em vez de suavizar a cadência", L"AES-256-GCM; volta automaticamente para TCP-TLS se bloqueado"};
    int tooltipsChecked = 0;
    // Wide windows: the R5.4 field report's cut texts now fit (toggle rows give the label the room up to the toggle).
    // 1280x800 at 150 % (853x533 DIP) also fits. Narrow, tall windows (rows on screen without scrolling): texts are cut
    // and the tooltip shows them whole.
    for (const Case vpCase : {Case{1280, 800, false}, Case{1920, 1080, false}, Case{1024, 768, false}, Case{853, 533, false},
                              Case{640, 1600, true}, Case{560, 1400, true}}) {
        OffscreenTarget target;
        ASSERT_TRUE(target.Init(vpCase.w, vpCase.h));
        ui::Canvas canvas;
        ASSERT_TRUE(canvas.Ok());
        client::ClientSettings settings;
        client::ClientShell shell(settings);
        shell.Navigate(client::Page::Settings);
        ui::Ui ui(canvas);
        const client::ShellModel model;
        const ui::Size vp{static_cast<float>(vpCase.w), static_cast<float>(vpCase.h)};
        std::vector<ui::TruncatedText> truncated;
        auto frame = [&](std::int64_t nowUs, std::vector<ui::InputEvent> ev) {
            client::ShellActions out;
            target.dc->BeginDraw();
            canvas.Begin(target.dc.Get());
            ui.BeginFrame({vp, pal, nowUs, true}, ev);
            shell.Draw(ui, model, out);
            ui.EndFrame();
            truncated = canvas.Truncated();
            canvas.End();
            (void)target.dc->EndDraw();
        };
        frame(1'000'000, {});
        frame(1'100'000, {});
        // Every recorded text is a real, non-empty string that the canvas could not fit.
        for (const auto& t : truncated) {
            EXPECT_FALSE(t.full.empty());
            const ui::Size natural = canvas.Measure(t.full, ui::TextStyle{12});
            EXPECT_GT(natural.w, 0.0f);
        }
        const ui::TruncatedText* target0 = nullptr;
        for (const auto& t : truncated) {
            if (t.visible.w > 4 && t.visible.h > 4) {
                target0 = &t;
                break;
            }
        }
        if (!vpCase.narrow) {
            for (const auto& t : truncated) {
                for (const auto& s : reported) EXPECT_NE(t.full, s) << vpCase.w << "x" << vpCase.h;
            }
        }
        if (!target0) {
            EXPECT_FALSE(vpCase.narrow) << "nothing cut at " << vpCase.w << "x" << vpCase.h << " (recorded " << truncated.size() << ")";
            continue;
        }
        const ui::TruncatedText hovered = *target0;
        const ui::Point at{hovered.visible.x + hovered.visible.w / 2, hovered.visible.y + hovered.visible.h / 2};
        ui::InputEvent move;
        move.type = ui::InputEvent::Type::MouseMove;
        move.x = at.x;
        move.y = at.y;
        frame(2'000'000, {move});
        EXPECT_TRUE(ui.ActiveTooltip().empty());
        EXPECT_GT(ui.NextRedrawDelayMs(), 0);
        frame(2'150'000, {});
        EXPECT_TRUE(ui.ActiveTooltip().empty());
        frame(2'320'000, {});
        EXPECT_EQ(ui.ActiveTooltip(), hovered.full);
        EXPECT_TRUE(Inside(ui.ActiveTooltipRect(), vp, 8.0f));
        ++tooltipsChecked;
        ui::InputEvent wheel;
        wheel.type = ui::InputEvent::Type::Wheel;
        wheel.x = at.x;
        wheel.y = at.y;
        wheel.wheel = -1;
        frame(2'400'000, {wheel});
        EXPECT_TRUE(ui.ActiveTooltip().empty());
        ui::InputEvent leave;
        leave.type = ui::InputEvent::Type::MouseLeave;
        frame(2'500'000, {leave});
        EXPECT_TRUE(ui.ActiveTooltip().empty());
    }
    SetCurrentLanguage(prev);
    // The pt-BR Settings page cuts at least one label at these sizes (the R5.4 field report showed four).
    EXPECT_GT(tooltipsChecked, 0);
}

TEST(R541Report, EndedSessionStillCarriesTheLastMetrics) {
    client::ShellModel m;
    auto none = client::ClientShell::BuildDiagnosticsText(m);
    EXPECT_EQ(none.find(L"Session:"), std::wstring::npos);

    auto& x = m.lastSessionMetrics;
    x.valid = true;
    x.transport = "UDP-GCM";
    x.recvFps = 59.7;
    x.renderFps = 59.6;
    x.mbps = 41.2;
    x.rttMs = 11.5;
    x.netRttJitterMs = 3.1;
    x.appQueueMs = 0.03;
    x.pacingP50Ms = 16.7;
    x.pacingP95Ms = 18.2;
    x.pacingP99Ms = 19.9;
    x.decodeMs = 0.28;
    x.renderMs = 0.82;
    x.audioBufferMs = 41;
    x.audioTargetMs = 40;
    x.audioUnderruns = 2;
    x.audioDrops = 1;
    x.udpLossPct = 0.5;
    x.udpFecRecovered = 1859;
    x.udpNackRecovered = 2492;
    x.udpNackRequested = 2925;
    x.udpIncompleteFrames = 11;
    x.keyRequests = 4;
    x.udpFallbacks = 0;
    m.lastSessionConfig.hostDisplayWidth = 2560;
    auto ended = client::ClientShell::BuildDiagnosticsText(m);
    EXPECT_NE(ended.find(L"Session: ended"), std::wstring::npos);
    for (const wchar_t* needle : {L"UDP-GCM", L"FPS recv 60", L"41.2 Mbps", L"RTT 11.5 ms", L"AppQ 0.03 ms", L"Pace p50 16.7 / p95 18.2 / p99 19.9 ms",
                                  L"Dec 0.28 ms", L"Rnd 0.82 ms", L"Audio buf 41 / target 40 ms, und 2, drp 1", L"UDP loss 0.50%", L"FEC 1859",
                                  L"NACK 2492/2925", L"Incomplete 11", L"KeyReq 4", L"Fallbacks 0", L"hostDisplay=2560x"}) {
        EXPECT_NE(ended.find(needle), std::wstring::npos) << "missing: " << std::string(needle, needle + wcslen(needle));
    }

    // While streaming the live numbers win and are marked live.
    m.metrics = x;
    m.metrics.keyRequests = 0;
    m.metrics.transport = "TCP-TLS";
    auto live = client::ClientShell::BuildDiagnosticsText(m);
    EXPECT_NE(live.find(L"Session: live"), std::wstring::npos);
    EXPECT_NE(live.find(L"Summary: TCP-TLS"), std::wstring::npos);
    EXPECT_NE(live.find(L"KeyReq 0"), std::wstring::npos);
    EXPECT_EQ(live.find(L"Session: ended"), std::wstring::npos);
}

TEST(R541Version, BuildLabel) {
    EXPECT_FALSE(kBuildLabel.empty());
    EXPECT_EQ(kBuildLabel.substr(0, 1), "R");  // exact label: R70Version.BuildLabel
}
