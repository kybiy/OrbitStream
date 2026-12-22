#pragma once
// Shared GPU test harness (presenting window, WGC + FrameCadence + NVENC host loop). R5.4.3, parametrised in R8.1.
#include <gtest/gtest.h>
#include <dwmapi.h>
#include <dxgi1_5.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "capture/WindowCapture.h"
#include "core/Clock.h"
#include "encoder/NvencEncoder.h"
#include "core/Log.h"
#include "host/CaptureEncodePipeline.h"
#include "host/FrameCadence.h"
#include "platform/D3D11.h"

#pragma comment(lib, "dwmapi.lib")

using namespace orbit;
using platform::ComPtr;

namespace {

ComPtr<IDXGIAdapter1> NvidiaAdapter() {
    ComPtr<IDXGIFactory1> f;
    if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return nullptr;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (d.VendorId == 0x10DE) return a;
    }
    return nullptr;
}

double DisplayRefreshHz() {
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    if (SUCCEEDED(::DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.rateRefresh.uiDenominator) {
        return static_cast<double>(ti.rateRefresh.uiNumerator) / ti.rateRefresh.uiDenominator;
    }
    return 0.0;
}

// A window that presents a changing colour at `fps` from its own thread (its own D3D11 device).
class PresentingWindow {
public:
    bool Start(IDXGIAdapter1* adapter, double fps) {
        fps_ = fps;
        thread_ = std::jthread([this, adapter](std::stop_token st) { Run(st, adapter); });
        for (int i = 0; i < 300 && !ready_.load(); ++i) ::Sleep(10);
        return ready_.load() && hwnd_ != nullptr;
    }
    void Stop() {
        thread_.request_stop();
        if (thread_.joinable()) thread_.join();
    }
    ~PresentingWindow() { Stop(); }
    [[nodiscard]] HWND Hwnd() const noexcept { return hwnd_; }
    [[nodiscard]] std::uint64_t Presents() const noexcept { return presents_.load(); }

private:
    void Run(std::stop_token st, IDXGIAdapter1* adapter) {
        const HINSTANCE inst = ::GetModuleHandleW(nullptr);
        WNDCLASSW wc{};
        wc.lpfnWndProc = ::DefWindowProcW;
        wc.hInstance = inst;
        wc.lpszClassName = L"OrbitCadenceTestWindow";
        ::RegisterClassW(&wc);
        RECT rc{0, 0, 640, 360};
        ::AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
        hwnd_ = ::CreateWindowExW(0, wc.lpszClassName, L"OrbitCadenceTarget", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 140, 140,
                                  rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, inst, nullptr);
        auto ctx = platform::CreateD3D11Device(adapter);
        ComPtr<IDXGISwapChain1> sc;
        if (hwnd_ && ctx) {
            ComPtr<IDXGIFactory2> f2;
            (void)::CreateDXGIFactory1(IID_PPV_ARGS(&f2));
            DXGI_SWAP_CHAIN_DESC1 d{};
            d.Width = 640;
            d.Height = 360;
            d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            d.BufferCount = 2;
            d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            if (f2) (void)f2->CreateSwapChainForHwnd(ctx->device.Get(), hwnd_, &d, nullptr, nullptr, &sc);
        }
        ready_ = true;
        if (!sc) return;
        HANDLE timer = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        const double periodUs = 1e6 / fps_;
        const std::int64_t t0 = NowUs();
        std::uint64_t n = 0;
        while (!st.stop_requested()) {
            MSG msg{};
            while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) ::DispatchMessageW(&msg);
            ComPtr<ID3D11Texture2D> back;
            if (SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(&back)))) {
                ComPtr<ID3D11RenderTargetView> rtv;
                if (SUCCEEDED(ctx->device->CreateRenderTargetView(back.Get(), nullptr, &rtv))) {
                    const float c = static_cast<float>(n % 64) / 63.0f;
                    const float color[4] = {c, 0.5f, 1.0f - c, 1.0f};
                    ctx->context->ClearRenderTargetView(rtv.Get(), color);
                }
            }
            (void)sc->Present(0, 0);
            ++n;
            presents_.store(n);
            const std::int64_t due = t0 + static_cast<std::int64_t>(static_cast<double>(n) * periodUs);
            const std::int64_t wait = due - NowUs();
            if (wait > 0 && timer) {
                LARGE_INTEGER li{};
                li.QuadPart = -wait * 10;
                if (::SetWaitableTimerEx(timer, &li, 0, nullptr, nullptr, nullptr, 0)) ::WaitForSingleObject(timer, 1000);
            }
        }
        if (timer) ::CloseHandle(timer);
        sc.Reset();
        ::DestroyWindow(hwnd_);
        MSG msg{};
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) ::DispatchMessageW(&msg);
        ::UnregisterClassW(wc.lpszClassName, inst);
    }

    double fps_ = 60;
    std::jthread thread_;
    std::atomic<bool> ready_{false};
    HWND hwnd_ = nullptr;
    std::atomic<std::uint64_t> presents_{0};
};

struct Intervals {
    std::vector<double> ms;
    [[nodiscard]] double Pct(double p) const {
        if (ms.empty()) return 0;
        auto v = ms;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, static_cast<std::size_t>(p * static_cast<double>(v.size() - 1) + 0.5))];
    }
};

class GpuCadence : public ::testing::Test {
protected:
    void SetUp() override {
        adapter_ = NvidiaAdapter();
        if (!adapter_) GTEST_SKIP() << "no NVIDIA adapter";
        auto ctx = platform::CreateD3D11Device(adapter_.Get());
        ASSERT_TRUE(ctx.has_value()) << ctx.error().Describe();
        d3d_ = *ctx;
    }
    ComPtr<IDXGIAdapter1> adapter_;
    platform::D3D11Context d3d_;
};

struct LoopResult {
    double fps = 0, p50 = 0, p95 = 0, maxMs = 0, wgcPerSec = 0, encodeMs = 0, encodeP95Ms = 0;
    int encoded = 0;
};

Intervals Collect(const std::vector<std::int64_t>& ts) {
    Intervals iv;
    for (std::size_t i = 1; i < ts.size(); ++i) iv.ms.push_back(static_cast<double>(ts[i] - ts[i - 1]) / 1000.0);
    return iv;
}

LoopResult Summarize(const std::vector<std::int64_t>& ts, double seconds, double encodeUsSum) {
    LoopResult r;
    const auto iv = Collect(ts);
    r.encoded = static_cast<int>(ts.size());
    r.fps = ts.size() > 1 ? static_cast<double>(ts.size() - 1) * 1e6 / static_cast<double>(ts.back() - ts.front()) : 0.0;
    (void)seconds;
    r.p50 = iv.Pct(0.5);
    r.p95 = iv.Pct(0.95);
    r.maxMs = iv.Pct(1.0);
    r.encodeMs = ts.empty() ? 0 : encodeUsSum / static_cast<double>(ts.size()) / 1000.0;
    return r;
}

struct Gpu1080pEncoder {
    std::unique_ptr<encoder::NvencEncoder> enc;
    std::unique_ptr<platform::VideoProcessor> vp;
    std::uint32_t srcW = 0, srcH = 0;
    int fps = 60;
    std::function<void(const encoder::EncodedFrame&)> sink;  // optional (decode check)
    bool Init(ID3D11Device* dev, int targetFps = 60, VideoCodec codec = VideoCodec::H264, std::uint32_t kbps = 15000) {
        fps = targetFps;
        encoder::EncoderSettings s;
        s.codec = codec;
        s.width = 1920;
        s.height = 1080;
        s.fps = static_cast<std::uint32_t>(targetFps);
        s.bitrateKbps = kbps;
        auto e = encoder::NvencEncoder::Create(dev, s);
        if (!e) return false;
        enc = std::move(*e);
        return true;
    }
    // Scale + colour-convert like the Host converter, then encode (synchronous NVENC, as in the Host loop).
    bool EncodeFrom(ID3D11Device* dev, ID3D11Texture2D* src, std::uint32_t w, std::uint32_t h, std::uint64_t n, double& encodeUs) {
        if (!vp || w != srcW || h != srcH) {
            auto v = platform::VideoProcessor::Create(dev, w, h, 1920, 1080, static_cast<std::uint32_t>(fps), platform::VideoProcessor::Space::RgbFull709,
                                                      platform::VideoProcessor::Space::YuvStudio709);
            if (!v) return false;
            vp = std::move(*v);
            srcW = w;
            srcH = h;
        }
        if (!vp->Blit(src, 0, {0, 0, static_cast<std::int32_t>(w), static_cast<std::int32_t>(h)}, enc->InputTexture(), {0, 0, 1920, 1080})) {
            return false;
        }
        encoder::EncodedFrame ef;
        if (!enc->Encode(n, NowUs(), n == 0, ef)) return false;
        encodeUs += static_cast<double>(ef.encodeEndUs - ef.encodeStartUs);
        if (sink) sink(ef);
        return true;
    }
};

// The Host game-window loop (CaptureEncodePipeline::Run), with the real WGC capture, cadence, converter and NVENC.
LoopResult RunHostLoop(platform::D3D11Context& d3d, HWND hwnd, std::int64_t minUpdateUs, host::CadenceMode mode, double seconds,
                      int targetFps = 60, VideoCodec codec = VideoCodec::H264, std::uint32_t kbps = 15000,
                      std::function<void(const encoder::EncodedFrame&)> sink = {}) {
    LoopResult bad;
    auto cap = capture::WindowCapture::Create(d3d.device.Get(), hwnd, false, minUpdateUs, targetFps > 60 ? 3u : 2u);
    if (!cap) return bad;
    Gpu1080pEncoder g;
    if (!g.Init(d3d.device.Get(), targetFps, codec, kbps)) return bad;
    g.sink = std::move(sink);
    host::FrameCadence cad(1'000'000 / targetFps, mode);
    const std::int64_t t0 = NowUs();
    cad.Reset(t0);
    const std::int64_t warmEnd = t0 + 700'000, end = warmEnd + static_cast<std::int64_t>(seconds * 1e6);
    std::vector<std::int64_t> ts;
    double encodeUs = 0;
    bool dirty = false;
    std::vector<double> encSamples;
    std::int64_t presented = 0;
    std::uint64_t n = 0, wgc0 = 0;
    while (NowUs() < end) {
        const std::int64_t now = NowUs();
        auto fr = (*cap)->AcquireUntilUs(std::min(cad.WakeUs(now, dirty, false), now + 50'000));
        if (!fr) return bad;
        if (fr->newImage) {
            presented = fr->presentedUs ? fr->presentedUs : fr->acquiredUs;
            cad.OnNewImage(presented);
            dirty = true;
        }
        if (!(*cap)->HasImage()) continue;
        if (!cad.Decide(NowUs(), dirty, false).encode) continue;
        const bool fresh = dirty;
        dirty = false;
        const bool counted = NowUs() >= warmEnd;
        if (!counted) wgc0 = (*cap)->ArrivedEvents();
        double us = 0;
        if (!g.EncodeFrom(d3d.device.Get(), (*cap)->Texture(), (*cap)->Width(), (*cap)->Height(), n++, us)) return bad;
        const std::int64_t done = NowUs();
        cad.OnEncoded(done, fresh, presented);
        if (counted) {
            ts.push_back(done);
            encodeUs += us;
            encSamples.push_back(us / 1000.0);
        }
    }
    auto r = Summarize(ts, seconds, encodeUs);
    r.wgcPerSec = static_cast<double>((*cap)->ArrivedEvents() - wgc0) / seconds;
    if (!encSamples.empty()) {
        std::sort(encSamples.begin(), encSamples.end());
        r.encodeP95Ms = encSamples[static_cast<std::size_t>(0.95 * static_cast<double>(encSamples.size() - 1))];
    }
    return r;
}

}  // namespace
