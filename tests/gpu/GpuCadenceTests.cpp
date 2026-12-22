// R5.4.3: real-timing cadence tests on the GPU (labelled "gpu"; run with ctest --preset x64-release-gpu).
//
// A test window owned by this process presents with a D3D11 flip-model swap chain at a controlled rate
// (60..220 fps, paced by a high-resolution waitable timer). The real WindowCapture (Windows.Graphics.Capture)
// captures it, and the real FrameCadence + VideoProcessor + NvencEncoder encode it on the GPU, exactly like the
// Host game-window loop. No real game, no input injection, no display mode change; each run lasts a few seconds.
#include <gtest/gtest.h>
#include "GpuHostLoopHarness.h"

using namespace orbit;
using platform::ComPtr;


// How many frames per second does WGC really deliver for a window presenting at N fps, with the Windows default
// MinUpdateInterval (R5.4.2 and earlier) and with OrbitStream's 1 ms (R5.4.3)?
TEST_F(GpuCadence, WgcDeliveryRateDefaultVsMinUpdateInterval) {
    std::printf("display refresh %.2f Hz\n", DisplayRefreshHz());
    for (std::int64_t minUs : {std::int64_t{0}, capture::kDefaultWgcMinUpdateIntervalUs})
    for (double fps : {60.0, 110.0, 144.0, 200.0}) {
        PresentingWindow win;
        ASSERT_TRUE(win.Start(adapter_.Get(), fps));
        ::Sleep(200);
        auto cap = capture::WindowCapture::Create(d3d_.device.Get(), win.Hwnd(), false, minUs);
        if (!cap && cap.error().code == ErrorCode::NotSupported) GTEST_SKIP() << "WGC unsupported";
        ASSERT_TRUE(cap.has_value()) << cap.error().Describe();
        std::printf("minUpdateInterval default %lld us applied %lld us\n", static_cast<long long>((*cap)->DefaultMinUpdateIntervalUs()),
                    static_cast<long long>((*cap)->AppliedMinUpdateIntervalUs()));
        const std::int64_t t0 = NowUs();
        std::int64_t last = 0;
        Intervals iv;
        int n = 0;
        const auto p0 = win.Presents();
        while (NowUs() - t0 < 3'000'000) {
            auto fr = (*cap)->AcquireUntilUs(NowUs() + 50'000);
            ASSERT_TRUE(fr.has_value()) << fr.error().Describe();
            if (!fr->newImage) continue;
            if (NowUs() - t0 < 500'000) { last = fr->acquiredUs; continue; }
            if (last) iv.ms.push_back((fr->acquiredUs - last) / 1000.0);
            last = fr->acquiredUs;
            ++n;
        }
        const double presented = (win.Presents() - p0) / 3.0;
        const double wgc = n / 2.5;
        std::printf("present %.0f fps (measured %.1f): wgc %.1f/s p50 %.2f p95 %.2f max %.2f ms\n", fps, presented, wgc,
                    iv.Pct(0.5), iv.Pct(0.95), iv.Pct(1.0));
        if (minUs > 0 && (*cap)->AppliedMinUpdateIntervalUs() == minUs) {
            // Every composed refresh gets through: at least ~90 % of min(present rate, refresh rate).
            EXPECT_GE(wgc, 0.9 * std::min(presented, DisplayRefreshHz() > 0 ? DisplayRefreshHz() : presented)) << fps;
        }
        cap->reset();
        win.Stop();
    }
}

// The Host loop end to end on the GPU: WGC capture of a window presenting at 60..200 fps -> FrameCadence ->
// VideoProcessor (scale to 1920x1080 NV12) -> NVENC H.264, timed for real. R5.4.3 (1 ms MinUpdateInterval) must
// sustain 59.5-60.5 fps; the Windows default (R5.4.2) is measured next to it for the before/after table.
TEST_F(GpuCadence, RealWgcNvencHostLoopSustains60Fps) {
    const double refresh = DisplayRefreshHz();
    std::printf("display refresh %.2f Hz\n", refresh);
    for (double fps : {60.0, 110.0, 144.0, 200.0}) {
        PresentingWindow win;
        ASSERT_TRUE(win.Start(adapter_.Get(), fps));
        ::Sleep(200);
        for (std::int64_t minUs : {std::int64_t{0}, capture::kDefaultWgcMinUpdateIntervalUs}) {
            const auto r = RunHostLoop(d3d_, win.Hwnd(), minUs, host::CadenceMode::PhaseLocked, 3.0);
            std::printf("source %3.0f fps, %s: wgc %.1f/s -> encoded %.2f fps (interval p50 %.2f / p95 %.2f / max %.2f ms) NVENC %.2f ms\n",
                        fps, minUs ? "R5.4.3 minUpdateInterval 1 ms" : "R5.4.2 Windows default  ", r.wgcPerSec, r.fps, r.p50, r.p95,
                        r.maxMs, r.encodeMs);
            ASSERT_GT(r.encoded, 0) << "host loop failed";
            if (minUs) {
                EXPECT_GE(r.fps, 59.5) << fps;
                EXPECT_LE(r.fps, 60.5) << fps;
                EXPECT_LE(r.p95, 21.0) << fps;
            } else if (refresh > 219 && refresh < 221 && fps > 100) {
                EXPECT_LT(r.fps, 57.0) << "the Windows default should reproduce the 55 fps ceiling at 220 Hz";
            }
        }
        win.Stop();
    }
}

// capture_cadence = fixed still works (R5.4 tick) on top of the uncapped capture.
TEST_F(GpuCadence, FixedTickFallbackStillEncodes) {
    PresentingWindow win;
    ASSERT_TRUE(win.Start(adapter_.Get(), 144.0));
    ::Sleep(200);
    const auto r = RunHostLoop(d3d_, win.Hwnd(), capture::kDefaultWgcMinUpdateIntervalUs, host::CadenceMode::FixedTick, 2.0);
    std::printf("fixed tick, source 144 fps: encoded %.2f fps (p50 %.2f / p95 %.2f ms)\n", r.fps, r.p50, r.p95);
    EXPECT_GT(r.fps, 50.0);
    EXPECT_LE(r.fps, 60.5);
}

// Offscreen variant (no window, no WGC): a D3D11 texture is updated on a modelled 220 Hz composition schedule for a
// 110-220 fps source, gated like WGC by a minimum update interval (16 ms = Windows default, 1 ms = R5.4.3), and
// encoded through the real FrameCadence + VideoProcessor + NVENC. Each encode is padded to >= 3.2 ms (the Host
// log showed 2.5-3.4 ms with a game loading the GPU). Waits use the high-resolution timer, like WindowCapture.
TEST_F(GpuCadence, OffscreenFeedWithRealNvencAndThreeMsEncode) {
    auto src = platform::CreateTexture2D(d3d_.device.Get(), 1920, 1080, DXGI_FORMAT_B8G8R8A8_UNORM,
                                         D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    ASSERT_TRUE(src.has_value()) << src.error().Describe();
    ComPtr<ID3D11RenderTargetView> rtv;
    ASSERT_TRUE(SUCCEEDED(d3d_.device->CreateRenderTargetView(src->Get(), nullptr, &rtv)));
    Gpu1080pEncoder g;
    ASSERT_TRUE(g.Init(d3d_.device.Get()));
    HANDLE timer = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    ASSERT_NE(timer, nullptr);
    auto sleepUntil = [&](std::int64_t due) {
        const std::int64_t w = due - NowUs();
        if (w <= 0) return;
        LARGE_INTEGER li{};
        li.QuadPart = -w * 10;
        if (::SetWaitableTimerEx(timer, &li, 0, nullptr, nullptr, nullptr, 0)) ::WaitForSingleObject(timer, 1000);
    };
    constexpr double kRefreshUs = 1e6 / 220.0;
    std::uint64_t n = 0;
    for (double fps : {110.0, 144.0, 220.0}) {
        for (std::int64_t minUs : {std::int64_t{16'000}, std::int64_t{1'000}}) {
            host::FrameCadence cad(1'000'000 / 60, host::CadenceMode::PhaseLocked);
            const std::int64_t t0 = NowUs();
            cad.Reset(t0);
            // Composition schedule: the game presents every 1/fps and DWM composes it on the next 220 Hz refresh. Like
            // the real WGC (measured by WgcDeliveryRateDefaultVsMinUpdateInterval), the session delivers the newest
            // content on the first refresh at least minUs after the previous delivery.
            std::int64_t lastDeliveredV = -1'000'000;
            double gameUs = 0;
            auto vblankOf = [&](double us) { return static_cast<std::int64_t>(std::ceil(us / kRefreshUs)); };
            auto nextDelivery = [&]() {
                while (vblankOf(gameUs) <= lastDeliveredV) gameUs += 1e6 / fps;  // first frame newer than the last delivery
                const std::int64_t gate = lastDeliveredV + static_cast<std::int64_t>(std::ceil((static_cast<double>(minUs) - 300.0) / kRefreshUs));
                const std::int64_t v = std::max(vblankOf(gameUs), gate);
                lastDeliveredV = v;
                return t0 + static_cast<std::int64_t>(static_cast<double>(v) * kRefreshUs);
            };
            std::int64_t next = nextDelivery(), presented = 0;
            bool dirty = false;
            std::vector<std::int64_t> ts;
            double encodeUs = 0;
            const std::int64_t warmEnd = t0 + 500'000, end = warmEnd + 2'500'000;
            while (NowUs() < end) {
                const std::int64_t now = NowUs();
                sleepUntil(std::min(next, std::min(cad.WakeUs(now, dirty, false), now + 50'000)));
                if (NowUs() >= next) {
                    const float c = static_cast<float>(n % 32) / 31.0f;
                    const float color[4] = {c, 0.3f, 0.6f, 1.0f};
                    d3d_.context->ClearRenderTargetView(rtv.Get(), color);
                    presented = next;
                    cad.OnNewImage(presented);
                    dirty = true;
                    while (next <= NowUs()) next = nextDelivery();
                }
                if (!cad.Decide(NowUs(), dirty, false).encode) continue;
                const bool fresh = dirty;
                dirty = false;
                const std::int64_t s0 = NowUs();
                double us = 0;
                ASSERT_TRUE(g.EncodeFrom(d3d_.device.Get(), src->Get(), 1920, 1080, n++, us));
                while (NowUs() - s0 < 3'200) {}  // pad the frame's work to >= 3.2 ms
                const std::int64_t done = NowUs();
                cad.OnEncoded(done, fresh, presented);
                if (done >= warmEnd) {
                    ts.push_back(done);
                    encodeUs += static_cast<double>(done - s0);
                }
            }
            const auto r = Summarize(ts, 2.5, encodeUs);
            std::printf("offscreen %3.0f fps source, minUpdateInterval %5lld us: encoded %.2f fps (p50 %.2f / p95 %.2f / max %.2f ms) work %.2f ms/frame\n",
                        fps, static_cast<long long>(minUs), r.fps, r.p50, r.p95, r.maxMs, r.encodeMs);
            if (minUs == 1'000) {
                EXPECT_GE(r.fps, 59.5) << fps;
                EXPECT_LE(r.fps, 60.5) << fps;
                EXPECT_LE(r.p95, 21.0) << fps;
            } else {
                EXPECT_LT(r.fps, 57.0) << fps;  // the 16 ms WGC default reproduces the 55 fps ceiling
            }
        }
    }
    ::CloseHandle(timer);
}

// The real Host pipeline (CaptureEncodePipeline::Run, GameWindow mode, default HostConfig video settings) on a test
// window presenting at 144 fps: 60 fps encoded and the R5.4.3 cadence summary written to the log.
TEST_F(GpuCadence, RealHostPipelineEncodes60FpsAndLogsCadence) {
    PresentingWindow win;
    ASSERT_TRUE(win.Start(adapter_.Get(), 144.0));
    ::Sleep(200);
    wchar_t tmp[MAX_PATH]{};
    ASSERT_GT(::GetTempPathW(MAX_PATH, tmp), 0u);
    const std::filesystem::path logPath = std::filesystem::path(tmp) / L"orbit_r543_gpu_cadence.log";
    std::error_code ec;
    std::filesystem::remove(logPath, ec);
    log::Configure(log::Level::Info, logPath, false);

    host::CaptureEncodeOptions opt;
    opt.sourceKind = host::CaptureSourceKind::GameWindow;
    opt.targetWindow = win.Hwnd();
    opt.video.width = 1920;
    opt.video.height = 1080;
    opt.video.fps = 60;
    opt.video.bitrateKbps = 15000;
    opt.video.captureCursor = false;
    const HWND target = win.Hwnd();
    opt.resolveWindow = [target] { return target; };
    auto pipe = host::CaptureEncodePipeline::Create(opt);
    ASSERT_TRUE(pipe.has_value()) << pipe.error().Describe();
    std::mutex mu;
    std::vector<std::int64_t> done;
    std::stop_source stop;
    std::jthread runner([&] {
        (void)(*pipe)->Run(stop.get_token(), [&](encoder::EncodedFrame&& f) {
            std::lock_guard lock(mu);
            done.push_back(f.encodeEndUs);
        });
    });
    ::Sleep(4'000);
    stop.request_stop();
    runner.join();
    pipe->reset();
    log::Configure(log::Level::Warn);
    win.Stop();

    std::vector<std::int64_t> steady;
    {
        std::lock_guard lock(mu);
        ASSERT_GT(done.size(), 60u);
        const std::int64_t from = done.front() + 1'000'000;
        for (auto t : done) if (t >= from) steady.push_back(t);
    }
    const auto r = Summarize(steady, 3.0, 0);
    std::printf("real CaptureEncodePipeline, source 144 fps: encoded %.2f fps (p50 %.2f / p95 %.2f / max %.2f ms)\n", r.fps, r.p50,
                r.p95, r.maxMs);
    EXPECT_GE(r.fps, 59.5);
    EXPECT_LE(r.fps, 60.5);
    EXPECT_LE(r.p95, 21.0);

    std::ifstream in(logPath);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    const auto at = text.find("cadence summary (capture ended)");
    ASSERT_NE(at, std::string::npos) << text.substr(0, 2000);
    const std::string line = text.substr(at, text.find('\n', at) - at);
    std::printf("%s\n", line.c_str());
    EXPECT_NE(line.find("minUpdateInterval 1000 us"), std::string::npos) << line;
    EXPECT_NE(line.find("mode=phase-locked"), std::string::npos) << line;
    EXPECT_NE(text.find("minUpdateInterval(default="), std::string::npos);
    in.close();
    std::filesystem::remove(logPath, ec);
}

// ---- R5.4.4: real WGC + NVENC teardown after the captured game PROCESS was terminated -------------------
// Field hang (R5.4.3, close-and-disconnect, 19/12 14:35:50Z): capture stopped, game terminated, then the
// pipeline (WGC session with MinUpdateInterval = 1 ms, NVENC, D3D11) was destroyed, and the worker never
// finished. This probe runs both orders against our own OrbitSampleGame (never a real/Steam game):
//   R5.4.4 order: stop Run -> destroy pipeline -> terminate game
//   R5.4.3 order: stop Run -> terminate game -> destroy pipeline
// Each teardown runs on a helper thread with a 15 s watchdog; a hang is reported instead of hanging ctest.
namespace {
struct ProbeResult {
    bool started = false;
    bool hung = false;
    double teardownMs = 0;
    std::size_t frames = 0;
};

HWND FindSampleGameWindow(DWORD pid) {
    struct Ctx { DWORD pid; HWND found; } ctx{pid, nullptr};
    ::EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        DWORD p = 0;
        ::GetWindowThreadProcessId(h, &p);
        wchar_t cls[64]{};
        ::GetClassNameW(h, cls, 64);
        if (p == c->pid && std::wstring(cls) == L"OrbitSampleGameWindow" && ::IsWindowVisible(h)) {
            c->found = h;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

ProbeResult RunTeardownProbe(const std::filesystem::path& gameExe, bool releaseBeforeTerminate) {
    ProbeResult r;
    std::wstring cmd = L"\"" + gameExe.wstring() + L"\" --width 1280 --height 720 --seconds 30 --title \"R544 teardown probe\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return r;
    HWND hwnd = nullptr;
    for (int i = 0; i < 100 && !hwnd; ++i) {
        ::Sleep(50);
        hwnd = FindSampleGameWindow(pi.dwProcessId);
    }
    if (!hwnd) {
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        return r;
    }
    ::Sleep(300);
    host::CaptureEncodeOptions opt;
    opt.sourceKind = host::CaptureSourceKind::GameWindow;
    opt.targetWindow = hwnd;
    opt.video.width = 1280;
    opt.video.height = 720;
    opt.video.fps = 60;
    opt.video.bitrateKbps = 8000;
    opt.video.captureCursor = false;
    opt.video.wgcMinUpdateIntervalUs = 1000;  // the R5.4.3 field setting
    opt.resolveWindow = [hwnd] { return hwnd; };
    auto created = host::CaptureEncodePipeline::Create(opt);
    if (!created) {
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        return r;
    }
    auto pipe = std::make_shared<std::unique_ptr<host::CaptureEncodePipeline>>(std::move(*created));
    r.started = true;
    auto frames = std::make_shared<std::atomic<std::size_t>>(0);
    {
        std::stop_source stop;
        std::jthread runner([&, frames] {
            (void)(*pipe)->Run(stop.get_token(), [frames](encoder::EncodedFrame&&) { ++*frames; });
        });
        ::Sleep(1500);
        stop.request_stop();
    }  // Run returned (the field log's "cadence summary (capture ended)")
    r.frames = frames->load();
    const HANDLE proc = pi.hProcess;
    auto done = std::make_shared<std::atomic<bool>>(false);
    const std::int64_t t0 = NowUs();
    std::thread teardown([pipe, proc, done, releaseBeforeTerminate] {
        if (releaseBeforeTerminate) {
            pipe->reset();
            ::TerminateProcess(proc, 1);
            ::WaitForSingleObject(proc, 5000);
        } else {
            ::TerminateProcess(proc, 1);
            ::WaitForSingleObject(proc, 5000);
            ::Sleep(5);  // like CloseGame -> finish(): the window is gone before the pipeline goes
            pipe->reset();
        }
        *done = true;
    });
    while (!done->load() && NowUs() - t0 < 15'000'000) ::Sleep(5);
    r.teardownMs = (NowUs() - t0) / 1000.0;
    if (done->load()) {
        teardown.join();
    } else {
        r.hung = true;
        teardown.detach();  // left blocked on purpose: reported, ExitProcess reclaims it
    }
    ::TerminateProcess(pi.hProcess, 1);
    ::CloseHandle(pi.hThread);
    if (!r.hung) ::CloseHandle(pi.hProcess);
    return r;
}
}  // namespace

TEST_F(GpuCadence, R544PipelineTeardownAroundTerminatedGameProcess) {
    wchar_t self[MAX_PATH]{};
    ASSERT_GT(::GetModuleFileNameW(nullptr, self, MAX_PATH), 0u);
    const auto gameExe = std::filesystem::path(self).parent_path() / L"OrbitSampleGame.exe";
    if (!std::filesystem::exists(gameExe)) GTEST_SKIP() << "OrbitSampleGame.exe not next to the test binary";
    int newHung = 0, oldHung = 0;
    double newWorst = 0, oldWorst = 0;
    for (int i = 0; i < 3; ++i) {
        const auto n = RunTeardownProbe(gameExe, true);
        ASSERT_TRUE(n.started) << "could not start / capture OrbitSampleGame";
        EXPECT_GT(n.frames, 30u);
        newHung += n.hung ? 1 : 0;
        newWorst = std::max(newWorst, n.teardownMs);
        std::printf("[R544-gpu] R5.4.4 order (release, then terminate) #%d: %zu frames, teardown %.1f ms%s\n", i, n.frames, n.teardownMs,
                    n.hung ? " HUNG" : "");
    }
    for (int i = 0; i < 3 && oldHung == 0; ++i) {  // the R5.4.3 order last: if it hangs, its thread stays blocked
        const auto o = RunTeardownProbe(gameExe, false);
        ASSERT_TRUE(o.started);
        oldHung += o.hung ? 1 : 0;
        oldWorst = std::max(oldWorst, o.teardownMs);
        std::printf("[R544-gpu] R5.4.3 order (terminate, then release) #%d: %zu frames, teardown %.1f ms%s\n", i, o.frames, o.teardownMs,
                    o.hung ? " HUNG" : "");
    }
    std::printf("[R544-gpu] worst teardown: R5.4.4 order %.1f ms (hung %d), R5.4.3 order %.1f ms (hung %d)\n", newWorst, newHung,
                oldWorst, oldHung);
    EXPECT_EQ(newHung, 0);
    EXPECT_LT(newWorst, 5000.0);
}
