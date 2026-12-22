// OrbitAudioProbe: validates WASAPI loopback capture. Lists playback devices,
// captures system audio for N seconds into a bounded queue, optionally writes
// a WAV file, and reports packet timing, effective sample rate and levels.
#include <windows.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <fstream>
#include <thread>

#include "audio/HostAudioControl.h"
#include "audio/ProcessLoopback.h"
#include "audio/WasapiLoopback.h"
#include "core/BoundedQueue.h"
#include "core/Clock.h"
#include "core/CommandLine.h"
#include "core/Config.h"
#include "core/Json.h"
#include "core/Log.h"
#include "platform/Win32.h"

using namespace orbit;

namespace {

void WriteWav(const std::wstring& path, const std::vector<float>& samples, std::uint32_t rate, std::uint16_t channels) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    const std::uint32_t dataBytes = static_cast<std::uint32_t>(samples.size() * sizeof(float));
    auto u32 = [&](std::uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](std::uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    f.write("RIFF", 4); u32(36 + dataBytes); f.write("WAVE", 4);
    f.write("fmt ", 4); u32(16); u16(3 /*IEEE float*/); u16(channels); u32(rate);
    u32(rate * channels * 4); u16(static_cast<std::uint16_t>(channels * 4)); u16(32);
    f.write("data", 4); u32(dataBytes);
    f.write(reinterpret_cast<const char*>(samples.data()), dataBytes);
}

// Quiet 440 Hz tone on one playback device until stopped.
Status PlayTone(const std::wstring& id, std::stop_token st) {
    platform::ComPtr<IMMDeviceEnumerator> e;
    ORBIT_HR(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&e)), "MMDeviceEnumerator");
    platform::ComPtr<IMMDevice> d;
    ORBIT_HR(e->GetDevice(id.c_str(), &d), "GetDevice");
    platform::ComPtr<IAudioClient> c;
    ORBIT_HR(d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &c), "Activate");
    WAVEFORMATEX wf{WAVE_FORMAT_IEEE_FLOAT, 2, 48000, 48000 * 8, 8, 32, 0};
    ORBIT_HR(c->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 1'000'000, 0, &wf, nullptr),
             "Initialize");
    platform::ComPtr<IAudioRenderClient> r;
    ORBIT_HR(c->GetService(IID_PPV_ARGS(&r)), "GetService");
    UINT32 size = 0;
    ORBIT_HR(c->GetBufferSize(&size), "GetBufferSize");
    ORBIT_HR(c->Start(), "Start");
    double ph = 0;
    while (!st.stop_requested()) {
        UINT32 pad = 0;
        ORBIT_HR(c->GetCurrentPadding(&pad), "GetCurrentPadding");
        const UINT32 n = size - pad;
        BYTE* data = nullptr;
        if (n && SUCCEEDED(r->GetBuffer(n, &data))) {
            auto* s = reinterpret_cast<float*>(data);
            for (UINT32 i = 0; i < n; ++i, ph += 2 * 3.14159265358979 * 440 / 48000) s[2 * i] = s[2 * i + 1] = static_cast<float>(0.03 * std::sin(ph));
            r->ReleaseBuffer(n, 0);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    c->Stop();
    return Ok();
}

DWORD HardwareSupport(const std::wstring& id) {
    platform::ComPtr<IMMDeviceEnumerator> e;
    platform::ComPtr<IMMDevice> d;
    platform::ComPtr<IAudioEndpointVolume> v;
    DWORD hw = 0;
    if (SUCCEEDED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&e))) && SUCCEEDED(e->GetDevice(id.c_str(), &d)) &&
        SUCCEEDED(d->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, &v))) {
        (void)v->QueryHardwareSupport(&hw);
    }
    return hw;
}

// R9.0: does each kind of loopback still deliver sound while the default playback device is muted? Plays a quiet tone from
// this process on the chosen device, mutes that device for ~1.2 s (HostAudioControl: crash-safe) and restores it.
struct FixedEndpoint final : audio::IEndpointMute {  // HostAudioControl aimed at the chosen device
    std::wstring id;
    std::unique_ptr<audio::IEndpointMute> real = audio::CreateWin32EndpointMute();
    explicit FixedEndpoint(std::wstring i) : id(std::move(i)) {}
    Result<std::wstring> DefaultRenderId() override { return id; }
    Result<bool> GetMute(const std::wstring& i) override { return real->GetMute(i); }
    Status SetMute(const std::wstring& i, bool m) override { return real->SetMute(i, m); }
};

int MuteTest(const audio::AudioDeviceInfo& dev) {
    const DWORD hw = HardwareSupport(dev.id);
    std::printf("device: %s%s\nhardware volume %s, hardware mute %s\n", dev.name.c_str(), dev.isDefault ? " [default]" : "",
                hw & ENDPOINT_HARDWARE_SUPPORT_VOLUME ? "yes" : "no", hw & ENDPOINT_HARDWARE_SUPPORT_MUTE ? "yes" : "no");
    auto proc = audio::ProcessLoopbackCapture::Create(::GetCurrentProcessId());
    auto endp = audio::WasapiLoopbackCapture::Create(dev.id, audio::AudioFormat{48000, 2});
    if (!proc || !endp) { std::fprintf(stderr, "error: audio devices unavailable\n"); return 1; }
    struct Meter {
        std::mutex m;
        double sum = 0;
        std::uint64_t n = 0;
        void Add(const audio::AudioPacket& p) {
            std::lock_guard l(m);
            for (const float s : p.samples) sum += static_cast<double>(s) * s;
            n += p.samples.size();
        }
        double Take() {
            std::lock_guard l(m);
            const double r = n ? std::sqrt(sum / static_cast<double>(n)) : -1.0;  // -1: no packets at all
            sum = 0;
            n = 0;
            return r;
        }
    } pm, em;
    std::jthread tone([&](std::stop_token st) {
        platform::ComScope c;
        if (auto r = PlayTone(dev.id, st); !r) std::fprintf(stderr, "tone: %s\n", r.error().Describe().c_str());
    });
    std::jthread a([&](std::stop_token st) { platform::ComScope c; (void)(*proc)->Run(st, [&](audio::AudioPacket&& p) { pm.Add(p); }); });
    std::jthread b([&](std::stop_token st) { platform::ComScope c; (void)(*endp)->Run(st, [&](audio::AudioPacket&& p) { em.Add(p); }); });
    auto measure = [&](const char* phase) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));  // settle
        (void)pm.Take();
        (void)em.Take();
        std::this_thread::sleep_for(std::chrono::milliseconds(900));
        const double p = pm.Take(), e = em.Take();
        std::printf("%-8s process-loopback rms %.5f | endpoint-loopback rms %.5f\n", phase, p, e);
    };
    measure("audible");
    wchar_t tmp[MAX_PATH]{};
    ::GetTempPathW(MAX_PATH, tmp);
    audio::HostAudioControl control(std::make_unique<FixedEndpoint>(dev.id), std::filesystem::path(tmp) / L"orbit-audio-probe-restore.txt");
    const auto st = control.Update(true);
    std::printf("mute: %s\n", std::string(audio::ToString(st)).c_str());
    measure("muted");
    control.Restore();
    measure("restored");
    auto check = audio::CreateWin32EndpointMute();
    const auto muted = check->GetMute(dev.id);
    std::printf("device muted now: %s\n", muted && *muted ? "yes" : "no");
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    CommandLine cli;
    cli.Option("seconds").Option("rate").Option("out").Option("device").Flag("list").Flag("mute-test").Flag("help");
    if (auto st = cli.Parse(CommandLine::FromWide(argc, argv)); !st || cli.Has("help")) {
        std::fprintf(stderr, "usage: OrbitAudioProbe [--list] [--device N] [--seconds 5] [--rate 48000] [--out capture.wav]\n");
        return st ? 0 : 2;
    }
    log::Configure(log::Level::Warn);
    platform::ComScope com;
    auto devices = audio::EnumerateRenderDevices();
    if (!devices) { std::fprintf(stderr, "error: %s\n", devices.error().Describe().c_str()); return 1; }
    if (cli.Has("list")) {
        for (std::size_t i = 0; i < devices->size(); ++i) {
            std::printf("%zu: %s%s\n", i, (*devices)[i].name.c_str(), (*devices)[i].isDefault ? " [default]" : "");
        }
        return 0;
    }
    if (cli.Has("mute-test")) {
        std::optional<std::size_t> want;
        if (const auto d = cli.Get("device")) want = ParseUInt(*d, 0, 64).value_or(64);
        for (std::size_t i = 0; i < devices->size(); ++i) {
            if (want ? *want == i : (*devices)[i].isDefault) return MuteTest((*devices)[i]);
        }
        std::fprintf(stderr, "error: bad --device\n");
        return 2;
    }
    std::uint32_t seconds = 5, rate = 48000;
    if (auto s = cli.Get("seconds")) seconds = ParseUInt(*s, 1, 600).value_or(5);
    if (auto r = cli.Get("rate")) rate = ParseUInt(*r, 8000, 192000).value_or(48000);
    std::wstring deviceId;
    if (auto d = cli.Get("device")) {
        auto idx = ParseUInt(*d, 0, 64);
        if (!idx || *idx >= devices->size()) { std::fprintf(stderr, "error: bad --device\n"); return 2; }
        deviceId = (*devices)[*idx].id;
    }

    auto capture = audio::WasapiLoopbackCapture::Create(deviceId, audio::AudioFormat{rate, 2});
    if (!capture) { std::fprintf(stderr, "error: %s\n", capture.error().Describe().c_str()); return 1; }

    // ~500 ms of 10 ms packets: a stalled consumer drops the oldest audio, never grows memory.
    BoundedQueue<audio::AudioPacket> queue(50, OverflowPolicy::DropOldest);
    Status runStatus = Ok();
    std::jthread worker([&](std::stop_token st) {
        platform::ComScope workerCom;
        runStatus = (*capture)->Run(st, [&](audio::AudioPacket&& p) { queue.Push(std::move(p)); });
    });

    std::vector<float> all;
    std::uint64_t packets = 0, frames = 0, discontinuities = 0, silentPackets = 0;
    std::int64_t firstTs = 0, lastTs = 0, maxGapUs = 0;
    float peak = 0;
    const std::int64_t end = NowUs() + static_cast<std::int64_t>(seconds) * 1'000'000;
    std::stop_source local;
    while (NowUs() < end) {
        auto p = queue.Pop(local.get_token(), std::chrono::milliseconds(100));
        if (!p) continue;
        ++packets;
        frames += p->frames;
        discontinuities += p->discontinuity;
        silentPackets += p->silent;
        if (firstTs == 0) firstTs = p->timestampUs;
        else maxGapUs = std::max(maxGapUs, p->timestampUs - lastTs);
        lastTs = p->timestampUs;
        for (float s : p->samples) peak = std::max(peak, std::fabs(s));
        if (cli.Has("out")) all.insert(all.end(), p->samples.begin(), p->samples.end());
    }
    worker.request_stop();
    worker.join();
    if (!runStatus) { std::fprintf(stderr, "error: %s\n", runStatus.error().Describe().c_str()); return 1; }
    if (auto out = cli.Get("out")) WriteWav(platform::Utf8ToWide(*out), all, rate, 2);

    const double spanS = (lastTs - firstTs) / 1e6;
    JsonWriter j;
    j.BeginObject();
    j.Field("device", (*capture)->DeviceName()).Field("requestedRate", rate);
    j.Field("packets", packets).Field("frames", frames).Field("silentPackets", silentPackets);
    j.Field("discontinuities", discontinuities).Field("droppedPackets", static_cast<std::uint64_t>(queue.DroppedCount()));
    j.Field("timestampSpanSeconds", spanS);
    j.Field("effectiveRateHz", spanS > 0 ? (frames - (packets ? frames / packets : 0)) / spanS : 0.0);
    j.Field("maxPacketGapMs", maxGapUs / 1000.0).Field("peakLevel", static_cast<double>(peak));
    j.EndObject();
    std::printf("%s\n", j.Str().c_str());
    return 0;
}
