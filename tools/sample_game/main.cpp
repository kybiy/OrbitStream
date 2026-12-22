// OrbitSampleGame: controlled native Win32/Direct2D test game used to validate
// game-only window capture, focus-gated input, process-loopback audio and lifecycle.
#include <windows.h>
#include <audioclient.h>
#include <d2d1.h>
#include <dwrite.h>
#include <mmdeviceapi.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <format>
#include <mutex>
#include <string>
#include <thread>

#include "core/Clock.h"
#include "core/CommandLine.h"
#include "platform/Win32.h"

using namespace orbit;
using platform::ComPtr;

namespace {

struct GameState {
    std::atomic<bool> focused{false};
    std::atomic<int> mouseX{640}, mouseY{360};
    std::atomic<int> wheelDelta{0};
    std::atomic<std::uint64_t> keyCount{0}, moveCount{0}, buttonCount{0};
    std::mutex textMutex;
    std::wstring lastEvent = L"(none)";
};

void RunAudioTone(std::stop_token stop) {
    platform::ComScope com;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) return;
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) return;
    ComPtr<IAudioClient> client;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client))) return;

    WAVEFORMATEXTENSIBLE wfx{};
    wfx.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wfx.Format.nChannels = 2;
    wfx.Format.nSamplesPerSec = 48000;
    wfx.Format.wBitsPerSample = 32;
    wfx.Format.nBlockAlign = 8;
    wfx.Format.nAvgBytesPerSec = 48000 * 8;
    wfx.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wfx.Samples.wValidBitsPerSample = 32;
    wfx.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    wfx.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

    if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, 400'000, 0, &wfx.Format, nullptr))) {
        return;
    }
    UINT32 bufFrames = 0;
    client->GetBufferSize(&bufFrames);
    ComPtr<IAudioRenderClient> render;
    if (FAILED(client->GetService(IID_PPV_ARGS(&render)))) return;
    if (FAILED(client->Start())) return;

    double phase = 0.0;
    const double step = 2.0 * 3.14159265358979323846 * 440.0 / 48000.0;
    while (!stop.stop_requested()) {
        UINT32 padding = 0;
        if (FAILED(client->GetCurrentPadding(&padding))) break;
        const UINT32 avail = bufFrames > padding ? bufFrames - padding : 0;
        if (avail > 0) {
            BYTE* data = nullptr;
            if (SUCCEEDED(render->GetBuffer(avail, &data)) && data) {
                auto* samples = reinterpret_cast<float*>(data);
                for (UINT32 i = 0; i < avail; ++i) {
                    const float s = static_cast<float>(0.08 * std::sin(phase));
                    samples[i * 2] = s;
                    samples[i * 2 + 1] = s;
                    phase += step;
                    if (phase > 6.283185307179586) phase -= 6.283185307179586;
                }
                render->ReleaseBuffer(avail, 0);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    client->Stop();
}

LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* state = reinterpret_cast<GameState*>(::GetWindowLongPtrW(h, GWLP_USERDATA));
    switch (m) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(l);
            ::SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            break;
        }
        case WM_SETFOCUS:
            if (state) state->focused = true;
            return 0;
        case WM_KILLFOCUS:
            if (state) state->focused = false;
            return 0;
        case WM_KEYDOWN:
            if (w == VK_ESCAPE) {
                ::DestroyWindow(h);
                return 0;
            }
            if (state) {
                ++state->keyCount;
                std::lock_guard lock(state->textMutex);
                state->lastEvent = std::format(L"KeyDown VK=0x{:02X}", static_cast<unsigned>(w));
            }
            return 0;
        case WM_KEYUP:
            if (state) {
                std::lock_guard lock(state->textMutex);
                state->lastEvent = std::format(L"KeyUp VK=0x{:02X}", static_cast<unsigned>(w));
            }
            return 0;
        case WM_MOUSEMOVE:
            if (state) {
                ++state->moveCount;
                state->mouseX = static_cast<int>(static_cast<short>(LOWORD(l)));
                state->mouseY = static_cast<int>(static_cast<short>(HIWORD(l)));
            }
            return 0;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
            if (state) {
                ++state->buttonCount;
                std::lock_guard lock(state->textMutex);
                state->lastEvent = (m == WM_LBUTTONDOWN) ? L"Mouse Left Down" : L"Mouse Right Down";
            }
            return 0;
        case WM_MOUSEWHEEL:
            if (state) state->wheelDelta += GET_WHEEL_DELTA_WPARAM(w);
            return 0;
        case WM_DESTROY:
            ::PostQuitMessage(0);
            return 0;
        default: break;
    }
    return ::DefWindowProcW(h, m, w, l);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    CommandLine cli;
    cli.Option("width").Option("height").Option("seconds").Option("title").Flag("audio").Flag("help");
    if (auto st = cli.Parse(CommandLine::FromWide(argc, argv)); !st || cli.Has("help")) {
        std::fprintf(stderr, "usage: OrbitSampleGame [--width 1280] [--height 720] [--seconds N] [--title TEXT] [--audio]\n");
        return st ? 0 : 2;
    }
    const int width = cli.Get("width") ? std::stoi(*cli.Get("width")) : 1280;
    const int height = cli.Get("height") ? std::stoi(*cli.Get("height")) : 720;
    const std::int64_t seconds = cli.Get("seconds") ? std::stoll(*cli.Get("seconds")) : 0;
    const std::wstring title = cli.Get("title") ? platform::Utf8ToWide(*cli.Get("title")) : L"OrbitSampleGame — Controlled Target";

    GameState state;
    const HINSTANCE inst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = ::LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"OrbitSampleGameWindow";
    ::RegisterClassExW(&wc);

    RECT rc{0, 0, width, height};
    ::AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
    HWND hwnd = ::CreateWindowExW(0, wc.lpszClassName, title.c_str(), WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                  80, 60, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, inst, &state);
    if (!hwnd) return 1;
    state.focused = (::GetForegroundWindow() == hwnd);

    ComPtr<ID2D1Factory> factory;
    ::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf());
    ComPtr<ID2D1HwndRenderTarget> rt;
    if (FAILED(factory->CreateHwndRenderTarget(
            D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_HARDWARE),
            D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(width, height), D2D1_PRESENT_OPTIONS_NONE), &rt))) {
        return 1;
    }
    rt->SetDpi(96.0f, 96.0f);
    ComPtr<ID2D1SolidColorBrush> fg, panel, accent, cursorBrush;
    rt->CreateSolidColorBrush(D2D1::ColorF(0.92f, 0.96f, 1.0f), &fg);
    rt->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.12f, 0.18f, 0.85f), &panel);
    rt->CreateSolidColorBrush(D2D1::ColorF(0.20f, 0.72f, 0.96f), &accent);
    rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.78f, 0.20f), &cursorBrush);

    ComPtr<IDWriteFactory> dw;
    ::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.GetAddressOf()));
    ComPtr<IDWriteTextFormat> fmt;
    dw->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                         24.0f, L"en-us", &fmt);

    std::jthread audioThread;
    if (cli.Has("audio")) {
        audioThread = std::jthread([](std::stop_token st) { RunAudioTone(st); });
    }

    const std::int64_t start = NowUs();
    std::uint64_t frame = 0;
    MSG msg{};
    while (true) {
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return 0;
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
        if (seconds && NowUs() - start >= seconds * 1'000'000) break;

        RECT cr{};
        ::GetClientRect(hwnd, &cr);
        const UINT cw = static_cast<UINT>(std::max<LONG>(1, cr.right - cr.left));
        const UINT ch = static_cast<UINT>(std::max<LONG>(1, cr.bottom - cr.top));
        if (rt->GetPixelSize().width != cw || rt->GetPixelSize().height != ch) {
            rt->Resize(D2D1::SizeU(cw, ch));
        }

        const double t = (NowUs() - start) / 1e6;
        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0.05f + 0.04f * static_cast<float>(std::sin(t * 1.1)),
                               0.10f + 0.05f * static_cast<float>(std::cos(t * 0.8)),
                               0.18f + 0.06f * static_cast<float>(std::sin(t * 0.5))));

        const float orbX = static_cast<float>(cw * 0.5 + std::cos(t * 2.2) * (cw * 0.30));
        const float orbY = static_cast<float>(ch * 0.58 + std::sin(t * 1.7) * (ch * 0.22));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(orbX, orbY), 48.0f, 48.0f), accent.Get());

        const float mx = static_cast<float>(std::clamp(state.mouseX.load(), 0, static_cast<int>(cw)));
        const float my = static_cast<float>(std::clamp(state.mouseY.load(), 0, static_cast<int>(ch)));
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(mx, my), 18.0f, 18.0f), cursorBrush.Get(), 3.0f);

        std::wstring lastEv;
        {
            std::lock_guard lock(state.textMutex);
            lastEv = state.lastEvent;
        }
        rt->FillRectangle(D2D1::RectF(24.0f, 24.0f, static_cast<float>(cw) - 24.0f, 195.0f), panel.Get());
        const std::wstring hud = std::format(
            L"OrbitSampleGame (Controlled Game Target)  |  {}x{}\n"
            L"Frame: {}   Time: {:.2f}s   Focus: {}\n"
            L"Input: keys={} moves={} buttons={} wheel={}   Last: {}\n"
            L"Press ESC or close window to return to OrbitStream Library",
            cw, ch, frame, t, state.focused.load() ? L"YES" : L"NO",
            state.keyCount.load(), state.moveCount.load(), state.buttonCount.load(), state.wheelDelta.load(), lastEv);
        rt->DrawTextW(hud.c_str(), static_cast<UINT32>(hud.size()), fmt.Get(),
                      D2D1::RectF(38.0f, 34.0f, static_cast<float>(cw) - 38.0f, 190.0f), fg.Get());

        if (rt->EndDraw() == D2DERR_RECREATE_TARGET) break;
        ++frame;
    }
    ::DestroyWindow(hwnd);
    return 0;
}
