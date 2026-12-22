#include "audio/WasapiLoopback.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <propsys.h>

#include <cstring>
#include <thread>

#include "core/Log.h"
#include "platform/Win32.h"

namespace orbit::audio {

using platform::ComPtr;

namespace {

// PKEY_Device_FriendlyName (functiondiscoverykeys_devpkey.h does not compile with
// WIN32_LEAN_AND_MEAN; the key value is fixed by the Windows ABI).
constexpr PROPERTYKEY kFriendlyNameKey{{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

std::string FriendlyName(IMMDevice* device) {
    ComPtr<IPropertyStore> props;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &props))) return "<unknown>";
    PROPVARIANT v;
    PropVariantInit(&v);
    std::string name = "<unknown>";
    if (SUCCEEDED(props->GetValue(kFriendlyNameKey, &v)) && v.vt == VT_LPWSTR) name = platform::WideToUtf8(v.pwszVal);
    PropVariantClear(&v);
    return name;
}

}  // namespace

Result<std::vector<AudioDeviceInfo>> EnumerateRenderDevices() {
    ComPtr<IMMDeviceEnumerator> enumerator;
    ORBIT_HR(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)),
             "CoCreateInstance(MMDeviceEnumerator)");
    std::wstring defaultId;
    ComPtr<IMMDevice> def;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &def))) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(def->GetId(&id))) {
            defaultId = id;
            ::CoTaskMemFree(id);
        }
    }
    ComPtr<IMMDeviceCollection> devices;
    ORBIT_HR(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices), "EnumAudioEndpoints");
    UINT count = 0;
    devices->GetCount(&count);
    std::vector<AudioDeviceInfo> result;
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> d;
        if (FAILED(devices->Item(i, &d))) continue;
        LPWSTR id = nullptr;
        if (FAILED(d->GetId(&id))) continue;
        AudioDeviceInfo info;
        info.id = id;
        ::CoTaskMemFree(id);
        info.name = FriendlyName(d.Get());
        info.isDefault = info.id == defaultId;
        result.push_back(std::move(info));
    }
    return result;
}

struct WasapiLoopbackCapture::Impl {
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    bool started = false;
    ~Impl() {
        if (started && client) client->Stop();
    }
};

WasapiLoopbackCapture::~WasapiLoopbackCapture() = default;

Result<std::unique_ptr<WasapiLoopbackCapture>> WasapiLoopbackCapture::Create(const std::wstring& deviceId, AudioFormat format) {
    if (format.channels != 2) return MakeError(ErrorCode::NotSupported, "only stereo capture is implemented");
    if (format.sampleRate != 44100 && format.sampleRate != 48000 && format.sampleRate != 96000) {
        return MakeError(ErrorCode::InvalidArgument, "sample rate must be 44100, 48000 or 96000 Hz");
    }
    std::unique_ptr<WasapiLoopbackCapture> c(new WasapiLoopbackCapture());
    c->impl_ = std::make_unique<Impl>();
    c->format_ = format;

    ComPtr<IMMDeviceEnumerator> enumerator;
    ORBIT_HR(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)),
             "CoCreateInstance(MMDeviceEnumerator)");
    ComPtr<IMMDevice> device;
    if (deviceId.empty()) {
        ORBIT_HR(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device), "GetDefaultAudioEndpoint(render)");
    } else {
        ORBIT_HR(enumerator->GetDevice(deviceId.c_str(), &device), "IMMDeviceEnumerator::GetDevice");
    }
    c->deviceName_ = FriendlyName(device.Get());
    ORBIT_HR(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &c->impl_->client), "Activate(IAudioClient)");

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

    constexpr REFERENCE_TIME kBuffer100ns = 200'000;  // 20 ms engine buffer: small, bounded
    ORBIT_HR(c->impl_->client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                          AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                              AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                          kBuffer100ns, 0, &wfx.Format, nullptr),
             "IAudioClient::Initialize(loopback)");
    ORBIT_HR(c->impl_->client->GetService(IID_PPV_ARGS(&c->impl_->capture)), "GetService(IAudioCaptureClient)");
    ORBIT_LOG_INFO("audio", "WASAPI loopback ready device='{}' rate={} channels={} format=float32", c->deviceName_,
                   format.sampleRate, format.channels);
    return c;
}

Status WasapiLoopbackCapture::Run(std::stop_token stop, const Sink& sink) {
    ORBIT_HR(impl_->client->Start(), "IAudioClient::Start");
    impl_->started = true;
    while (!stop.stop_requested()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        UINT32 packetFrames = 0;
        ORBIT_HR(impl_->capture->GetNextPacketSize(&packetFrames), "GetNextPacketSize");
        while (packetFrames > 0) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 devicePosition = 0, qpcPosition = 0;
            ORBIT_HR(impl_->capture->GetBuffer(&data, &frames, &flags, &devicePosition, &qpcPosition), "GetBuffer");
            AudioPacket p;
            p.frames = frames;
            p.timestampUs = static_cast<std::int64_t>(qpcPosition / 10);  // 100 ns units -> us (QPC timebase)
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
