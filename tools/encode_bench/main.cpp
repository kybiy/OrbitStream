// OrbitEncodeBench: runs the real host capture+encode pipeline (DXGI Desktop
// Duplication -> GPU colour conversion -> NVENC H.264) for a fixed duration,
// optionally writes the Annex-B elementary stream, and reports measurements.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <format>
#include <fstream>
#include <numeric>
#include <thread>
#include <vector>

#include "core/CommandLine.h"
#include "core/Config.h"
#include "core/Json.h"
#include "core/Log.h"
#include "diagnostics/GpuUsage.h"
#include "host/CaptureEncodePipeline.h"
#include "platform/ProcessMetrics.h"
#include "platform/Win32.h"

using namespace orbit;

namespace {

void Usage() {
    std::fprintf(stderr,
                 "usage: OrbitEncodeBench [--display N] [--width W] [--height H] [--fps F] [--bitrate KBPS|low|medium|high|ultra]\n"
                 "                        [--seconds S] [--out file.h264] [--repeat-static] [--no-cursor] [--json]\n"
                 "                        [--log-level trace|debug|info|warn|error]\n"
                 "  --repeat-static  encode every tick even when the desktop is unchanged (encoder throughput test)\n");
}

struct Series {
    std::vector<double> v;
    void Add(double x) { v.push_back(x); }
    [[nodiscard]] double Mean() const { return v.empty() ? 0 : std::accumulate(v.begin(), v.end(), 0.0) / v.size(); }
    [[nodiscard]] double Max() const { return v.empty() ? 0 : *std::max_element(v.begin(), v.end()); }
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
    CommandLine cli;
    cli.Option("display").Option("width").Option("height").Option("fps").Option("bitrate").Option("seconds").Option("out")
        .Option("log-level").Flag("repeat-static").Flag("no-cursor").Flag("json").Flag("help");
    if (auto st = cli.Parse(CommandLine::FromWide(argc, argv)); !st || cli.Has("help")) {
        if (!st) std::fprintf(stderr, "error: %s\n", st.error().message.c_str());
        Usage();
        return st ? 0 : 2;
    }

    log::Level level = log::Level::Info;
    if (auto l = cli.Get("log-level"); l && !log::ParseLevel(*l, level)) {
        std::fprintf(stderr, "error: bad --log-level\n");
        return 2;
    }
    log::Configure(level);

    HostConfig hc;
    std::uint32_t seconds = 10;
    for (const auto& [k, v] : cli.Values()) {
        if (k == "seconds") {
            auto s = ParseUInt(v, 1, 86'400);
            if (!s) { std::fprintf(stderr, "error: --seconds: %s\n", s.error().message.c_str()); return 2; }
            seconds = *s;
        } else if (k != "out" && k != "log-level") {
            if (auto st = ApplyHostSetting(hc, k, v); !st) {
                std::fprintf(stderr, "error: --%s: %s\n", k.c_str(), st.error().message.c_str());
                return 2;
            }
        }
    }
    hc.video.captureCursor = !cli.Has("no-cursor");
    if (auto st = hc.video.Validate(); !st) {
        std::fprintf(stderr, "error: %s\n", st.error().Describe().c_str());
        return 2;
    }

    platform::ComScope com;

    // System-wide GPU engine baseline BEFORE OrbitStream starts encoding (other
    // apps such as overlays or recorders may already be using NVENC).
    diagnostics::GpuUsageSampler gpu;
    (void)gpu.Sample();
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    const auto gpuBaseline = gpu.Sample();

    host::CaptureEncodeOptions opts;
    opts.displayIndex = hc.displayIndex;
    opts.video = hc.video;
    opts.repeatStaticFrames = cli.Has("repeat-static");
    auto pipeline = host::CaptureEncodePipeline::Create(opts);
    if (!pipeline) {
        std::fprintf(stderr, "error: %s\n", pipeline.error().Describe().c_str());
        return 1;
    }

    std::ofstream file;
    if (auto out = cli.Get("out")) {
        file.open(platform::Utf8ToWide(*out), std::ios::binary | std::ios::trunc);
        if (!file) {
            std::fprintf(stderr, "error: cannot open %s\n", out->c_str());
            return 1;
        }
    }

    platform::ProcessMetrics proc;
    const auto startMem = proc.Sample();

    Status runStatus = Ok();
    std::uint64_t bytesWritten = 0;
    std::atomic<bool> workerDone{false};
    std::jthread worker([&](std::stop_token st) {
        platform::SetCurrentThreadName(L"orbit-capture-encode");
        runStatus = (*pipeline)->Run(st, [&](encoder::EncodedFrame&& f) {
            if (file.is_open()) file.write(reinterpret_cast<const char*>(f.data.data()), static_cast<std::streamsize>(f.data.size()));
            bytesWritten += f.data.size();
        });
        workerDone = true;
    });

    Series fps, capFps, kbps, encMs, encMax, convMs, latMs, latMax, cpu, gpuEnc, gpu3d;
    std::uint64_t peakWs = 0, peakPrivate = 0;
    platform::ProcessSample last{};
    for (std::uint32_t s = 0; s < seconds; ++s) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const auto ps = (*pipeline)->Stats();
        last = proc.Sample();
        const auto g = gpu.Sample();
        peakWs = std::max(peakWs, last.workingSetBytes);
        peakPrivate = std::max(peakPrivate, last.privateBytes);
        if (s > 0) {  // skip the warm-up second
            fps.Add(ps.encodedFps);
            capFps.Add(ps.captureFps);
            kbps.Add(ps.encodedKbps);
            if (ps.encodeMs.samples) { encMs.Add(ps.encodeMs.avgMs); encMax.Add(ps.encodeMs.maxMs); }
            if (ps.convertMs.samples) convMs.Add(ps.convertMs.avgMs);
            if (ps.hostLatencyMs.samples) { latMs.Add(ps.hostLatencyMs.avgMs); latMax.Add(ps.hostLatencyMs.maxMs); }
            cpu.Add(last.cpuPercent);
            if (g.available) { gpuEnc.Add(g.videoEncode); gpu3d.Add(g.graphics3D); }
        }
        std::fprintf(stderr,
                     "[%3us] capture=%5.1f fps encoded=%5.1f fps %7.0f kbps | encode avg %.2f ms max %.2f | acquire->bitstream avg %.2f ms | "
                     "cpu %.1f%% ws %.1f MiB private %.1f MiB | gpu enc %.0f%% 3d %.0f%%\n",
                     s + 1, ps.captureFps, ps.encodedFps, ps.encodedKbps, ps.encodeMs.avgMs, ps.encodeMs.maxMs,
                     ps.hostLatencyMs.avgMs, last.cpuPercent, last.workingSetBytes / 1048576.0, last.privateBytes / 1048576.0,
                     g.videoEncode, g.graphics3D);
        if (workerDone) break;  // pipeline stopped on its own (error)
    }
    worker.request_stop();
    worker.join();
    if (!runStatus) {
        std::fprintf(stderr, "pipeline error: %s\n", runStatus.error().Describe().c_str());
        return 1;
    }
    const auto final = (*pipeline)->Stats();

    JsonWriter j;
    j.BeginObject();
    j.Field("adapter", final.adapterName).Field("encoder", final.encoderName);
    j.Field("source", std::format("{}x{}", final.sourceWidth, final.sourceHeight));
    j.Field("encode", std::format("{}x{}@{}", hc.video.width, hc.video.height, hc.video.fps));
    j.Field("bitrateTargetKbps", hc.video.bitrateKbps).Field("repeatStatic", opts.repeatStaticFrames);
    j.Field("seconds", seconds).Field("framesEncoded", final.framesEncoded).Field("keyframes", final.keyframes);
    j.Field("bytes", bytesWritten).Field("captureRestarts", final.captureRestarts);
    j.Field("captureFpsMean", capFps.Mean()).Field("encodedFpsMean", fps.Mean()).Field("encodedKbpsMean", kbps.Mean());
    j.Field("encodeMsMean", encMs.Mean()).Field("encodeMsMax", encMax.Max()).Field("convertSubmitMsMean", convMs.Mean());
    j.Field("acquireToBitstreamMsMean", latMs.Mean()).Field("acquireToBitstreamMsMax", latMax.Max());
    j.Field("cpuPercentMean", cpu.Mean()).Field("cpuPercentMax", cpu.Max());
    j.Field("workingSetStartMiB", startMem.workingSetBytes / 1048576.0).Field("workingSetEndMiB", last.workingSetBytes / 1048576.0);
    j.Field("workingSetPeakMiB", peakWs / 1048576.0);
    j.Field("privateStartMiB", startMem.privateBytes / 1048576.0).Field("privateEndMiB", last.privateBytes / 1048576.0);
    j.Field("privatePeakMiB", peakPrivate / 1048576.0);
    j.Field("gpuVideoEncodePercentBaseline", gpuBaseline.videoEncode).Field("gpu3dPercentBaseline", gpuBaseline.graphics3D);
    j.Field("gpuVideoEncodePercentMean", gpuEnc.Mean()).Field("gpu3dPercentMean", gpu3d.Mean());
    j.EndObject();
    std::printf("%s\n", j.Str().c_str());
    return 0;
}
