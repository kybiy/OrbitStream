// OrbitTestPattern: an animated, v-synced window at the desktop origin used to
// (1) give the capture pipeline real moving content and (2) embed a visual
// QPC timestamp (see diagnostics/LatencyBarcode.h) for latency measurement.
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

#include <cmath>
#include <cstdio>
#include <format>
#include <string>

#include "core/Clock.h"
#include "core/CommandLine.h"
#include "diagnostics/LatencyBarcode.h"
#include "platform/Win32.h"

using namespace orbit;
using platform::ComPtr;

namespace {

LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DESTROY) { ::PostQuitMessage(0); return 0; }
    if (m == WM_KEYDOWN && w == VK_ESCAPE) { ::DestroyWindow(h); return 0; }
    return ::DefWindowProcW(h, m, w, l);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    CommandLine cli;
    cli.Option("width").Option("height").Option("seconds").Flag("help");
    if (auto st = cli.Parse(CommandLine::FromWide(argc, argv)); !st || cli.Has("help")) {
        std::fprintf(stderr, "usage: OrbitTestPattern [--width 1280] [--height 360] [--seconds N]   (Esc closes)\n");
        return st ? 0 : 2;
    }
    const int width = cli.Get("width") ? std::stoi(*cli.Get("width")) : 1280;
    const int height = cli.Get("height") ? std::stoi(*cli.Get("height")) : 360;
    const std::int64_t seconds = cli.Get("seconds") ? std::stoll(*cli.Get("seconds")) : 0;

    const HINSTANCE inst = ::GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"OrbitTestPattern";
    ::RegisterClassW(&wc);
    // Borderless, top-most, at the desktop origin so the barcode position is known.
    HWND hwnd = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"OrbitStream test pattern",
                                  WS_POPUP | WS_VISIBLE, 0, 0, width, height, nullptr, nullptr, inst, nullptr);
    if (!hwnd) return 1;

    ComPtr<ID2D1Factory> factory;
    ::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf());
    ComPtr<ID2D1HwndRenderTarget> rt;
    if (FAILED(factory->CreateHwndRenderTarget(
            D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_HARDWARE),
            D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(width, height), D2D1_PRESENT_OPTIONS_NONE), &rt))) {
        std::fprintf(stderr, "cannot create render target\n");
        return 1;
    }
    rt->SetDpi(96.0f, 96.0f);  // draw in physical pixels
    ComPtr<ID2D1SolidColorBrush> white, black, accent;
    rt->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &white);
    rt->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Black), &black);
    rt->CreateSolidColorBrush(D2D1::ColorF(0.1f, 0.7f, 1.0f), &accent);
    ComPtr<IDWriteFactory> dw;
    ::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.GetAddressOf()));
    ComPtr<IDWriteTextFormat> fmt;
    dw->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                         48.0f, L"en-us", &fmt);

    const std::int64_t start = NowUs();
    std::uint64_t frame = 0;
    MSG msg{};
    while (true) {
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return 0;
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
        if (seconds && NowUs() - start > seconds * 1'000'000) break;
        const double t = (NowUs() - start) / 1e6;
        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0.5f + 0.5f * static_cast<float>(std::sin(t)), 0.25f, 0.5f + 0.5f * static_cast<float>(std::cos(t * 0.7))));
        const float x = static_cast<float>((std::fmod(t * 600.0, width - 120.0)));
        rt->FillRectangle(D2D1::RectF(x, 80.0f, x + 120.0f, 200.0f), accent.Get());
        const std::wstring label = std::format(L"frame {}   t={:.3f}s", frame, t);
        rt->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), fmt.Get(), D2D1::RectF(20, 230, static_cast<float>(width), 300), white.Get());

        // Timestamp taken as late as possible before EndDraw() presents (v-synced).
        const std::uint64_t now = static_cast<std::uint64_t>(NowUs());
        constexpr int B = diagnostics::LatencyBarcode::kBlockPx;
        rt->FillRectangle(D2D1::RectF(0, 0, static_cast<float>(diagnostics::LatencyBarcode::kBlocks * B), static_cast<float>(B)), black.Get());
        for (int i = 0; i < diagnostics::LatencyBarcode::kBlocks; ++i) {
            if (diagnostics::LatencyBarcode::BlockIsWhite(now, i)) {
                rt->FillRectangle(D2D1::RectF(static_cast<float>(i * B), 0, static_cast<float>((i + 1) * B), static_cast<float>(B)), white.Get());
            }
        }
        if (rt->EndDraw() == D2DERR_RECREATE_TARGET) break;
        ++frame;
    }
    ::DestroyWindow(hwnd);
    return 0;
}
