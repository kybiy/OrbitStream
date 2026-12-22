#include "audio/ProcessLoopback.h"

#include <windows.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <wrl/implements.h>

#include <cstring>
#include <format>
#include <thread>

#include "core/Clock.h"
#include "core/Log.h"
#include "platform/Win32.h"

namespace orbit::audio {
namespace {

class ActivateHandler final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                          Microsoft::WRL::FtmBase, IActivateAudioInterfaceCompletionHandler> {
public:
    ActivateHandler() : event(::CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}

    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
        HRESULT hrActivate = E_FAIL;
        platform::ComPtr<IUnknown> unk;
        const HRESULT hrGet = operation->GetActivateResult(&hrActivate, &unk);
        activateHr = SUCCEEDED(hrGet) ? hrActivate : hrGet;
        if (SUCCEEDED(activateHr) && unk) {
            activateHr = unk.As(&client);
        }
        if (event) ::SetEvent(event.Get());
        return S_OK;
    }

    platform::UniqueHandle event;
    HRESULT activateHr = E_FAIL;
    platform::ComPtr<IAudioClient> client;
};

bool IsProcessRunning(std::uint32_t pid) {
    if (pid == 0) return false;
    HANDLE h = ::OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return false;
    const DWORD w = ::WaitForSingleObject(h, 0);
    ::CloseHandle(h);
    return w == WAIT_TIMEOUT;
}

}  // namespace

struct ProcessLoopbackCapture::Impl {
    platform::ComPtr<IAudioClient> client;
    platform::ComPtr<IAudioCaptureClient> capture;
    bool started = false;
    ~Impl() {
        if (started && client) client->Stop();
    }
};

ProcessLoopbackCapture::~ProcessLoopbackCapture() = default;

Result<std::unique_ptr<ProcessLoopbackCapture>> ProcessLoopbackCapture::Create(std::uint32_t targetProcessId,
                                                                               AudioFormat format) {
    if (targetProcessId == 0 || !IsProcessRunning(targetProcessId)) {
        return MakeError(ErrorCode::InvalidArgument,
                         "process-loopback capture requires an active authorised game PID (refusing system-wide fallback)");
    }
    if (format.channels != 2 || format.sampleRate != 48000) {
        return MakeError(ErrorCode::NotSupported, "process-loopback capture requires 48000 Hz stereo");
    }

    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = targetProcessId;
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT pv{};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(params);
    pv.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

    auto handler = Microsoft::WRL::Make<ActivateHandler>();
    if (!handler->event) return MakeError(ErrorCode::Internal, "CreateEventW failed for ProcessLoopback");

    platform::ComPtr<IActivateAudioInterfaceAsyncOperation> asyncOp;
    ORBIT_HR(::ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv,
                                           handler.Get(), &asyncOp),
             "ActivateAudioInterfaceAsync(PROCESS_LOOPBACK)");

    if (::WaitForSingleObject(handler->event.Get(), 3000) != WAIT_OBJECT_0) {
        return MakeError(ErrorCode::Timeout, "process-loopback audio activation timed out");
    }
    ORBIT_HR(handler->activateHr, "process-loopback IAudioClient activation");
    if (!handler->client) return MakeError(ErrorCode::Unavailable, "process-loopback returned null IAudioClient");

    WAVEFORMATEXTENSIBLE wfx{};
    wfx.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wfx.Format.nChannels = format.channels;
    wfx.Format.nSamplesPerSec = format.sampleRate;
    wfx.Format.wBitsPerSample = 32;
    wfx.Format.nBlockAlign = static_cast<WORD>(format.channels * 4);
    wfx.Format.nAvgBytesPerSec = format.sampleRate * wfx.Format.nBlockAlign;
    wfx.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wfx.Samples.wValidBitsPerSample = 32;
    wfx.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    wfx.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

    constexpr REFERENCE_TIME kBuffer100ns = 200'000;  // 20 ms
    ORBIT_HR(handler->client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                         AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                             AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                         kBuffer100ns, 0, &wfx.Format, nullptr),
             "IAudioClient::Initialize(process-loopback)");

    std::unique_ptr<ProcessLoopbackCapture> out(new ProcessLoopbackCapture());
    out->impl_ = std::make_unique<Impl>();
    out->impl_->client = handler->client;
    out->format_ = format;
    out->pid_ = targetProcessId;
    ORBIT_HR(out->impl_->client->GetService(IID_PPV_ARGS(&out->impl_->capture)), "GetService(IAudioCaptureClient)");
    ORBIT_LOG_INFO("audio", "process-loopback WASAPI capture ready (pid_tree={}, 48kHz stereo float32)",
                   targetProcessId);
    return out;
}

Status ProcessLoopbackCapture::Run(std::stop_token stop, const Sink& sink) {
    ORBIT_HR(impl_->client->Start(), "IAudioClient::Start(process-loopback)");
    impl_->started = true;
    while (!stop.stop_requested()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        UINT32 packetFrames = 0;
        ORBIT_HR(impl_->capture->GetNextPacketSize(&packetFrames), "GetNextPacketSize");
        while (packetFrames > 0) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 devPos = 0, qpcPos = 0;
            ORBIT_HR(impl_->capture->GetBuffer(&data, &frames, &flags, &devPos, &qpcPos), "GetBuffer");
            AudioPacket p;
            p.frames = frames;
            p.timestampUs = qpcPos ? static_cast<std::int64_t>(qpcPos / 10) : NowUs();
            p.discontinuity = (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
            p.silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            p.samples.resize(static_cast<std::size_t>(frames) * format_.channels);
            if (!p.silent && data) std::memcpy(p.samples.data(), data, p.samples.size() * sizeof(float));
            ORBIT_HR(impl_->capture->ReleaseBuffer(frames), "ReleaseBuffer");
            sink(std::move(p));
            ORBIT_HR(impl_->capture->GetNextPacketSize(&packetFrames), "GetNextPacketSize");
        }
    }
    impl_->client->Stop();
    impl_->started = false;
    return Ok();
}

}  // namespace orbit::audio
