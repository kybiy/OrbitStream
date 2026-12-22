#include "encoder/NvencEncoder.h"

#include <windows.h>

#include <ffnvcodec/nvEncodeAPI.h>

#include <cstring>
#include <format>

#include "core/Clock.h"
#include "core/Log.h"
#include "platform/D3D11.h"

namespace orbit::encoder {
namespace {

using platform::ComPtr;

using PfnCreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
using PfnGetMaxVersion = NVENCSTATUS(NVENCAPI*)(uint32_t*);

std::string_view StatusName(NVENCSTATUS s) {
    switch (s) {
        case NV_ENC_SUCCESS: return "NV_ENC_SUCCESS";
        case NV_ENC_ERR_NO_ENCODE_DEVICE: return "NV_ENC_ERR_NO_ENCODE_DEVICE";
        case NV_ENC_ERR_UNSUPPORTED_DEVICE: return "NV_ENC_ERR_UNSUPPORTED_DEVICE";
        case NV_ENC_ERR_INVALID_ENCODERDEVICE: return "NV_ENC_ERR_INVALID_ENCODERDEVICE";
        case NV_ENC_ERR_INVALID_DEVICE: return "NV_ENC_ERR_INVALID_DEVICE";
        case NV_ENC_ERR_DEVICE_NOT_EXIST: return "NV_ENC_ERR_DEVICE_NOT_EXIST";
        case NV_ENC_ERR_INVALID_PTR: return "NV_ENC_ERR_INVALID_PTR";
        case NV_ENC_ERR_INVALID_EVENT: return "NV_ENC_ERR_INVALID_EVENT";
        case NV_ENC_ERR_INVALID_PARAM: return "NV_ENC_ERR_INVALID_PARAM";
        case NV_ENC_ERR_INVALID_CALL: return "NV_ENC_ERR_INVALID_CALL";
        case NV_ENC_ERR_OUT_OF_MEMORY: return "NV_ENC_ERR_OUT_OF_MEMORY";
        case NV_ENC_ERR_ENCODER_NOT_INITIALIZED: return "NV_ENC_ERR_ENCODER_NOT_INITIALIZED";
        case NV_ENC_ERR_UNSUPPORTED_PARAM: return "NV_ENC_ERR_UNSUPPORTED_PARAM";
        case NV_ENC_ERR_LOCK_BUSY: return "NV_ENC_ERR_LOCK_BUSY";
        case NV_ENC_ERR_NOT_ENOUGH_BUFFER: return "NV_ENC_ERR_NOT_ENOUGH_BUFFER";
        case NV_ENC_ERR_INVALID_VERSION: return "NV_ENC_ERR_INVALID_VERSION";
        case NV_ENC_ERR_MAP_FAILED: return "NV_ENC_ERR_MAP_FAILED";
        case NV_ENC_ERR_NEED_MORE_INPUT: return "NV_ENC_ERR_NEED_MORE_INPUT";
        case NV_ENC_ERR_ENCODER_BUSY: return "NV_ENC_ERR_ENCODER_BUSY";
        case NV_ENC_ERR_EVENT_NOT_REGISTERD: return "NV_ENC_ERR_EVENT_NOT_REGISTERD";
        case NV_ENC_ERR_GENERIC: return "NV_ENC_ERR_GENERIC";
        case NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY: return "NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY";
        case NV_ENC_ERR_UNIMPLEMENTED: return "NV_ENC_ERR_UNIMPLEMENTED";
        case NV_ENC_ERR_RESOURCE_REGISTER_FAILED: return "NV_ENC_ERR_RESOURCE_REGISTER_FAILED";
        case NV_ENC_ERR_RESOURCE_NOT_REGISTERED: return "NV_ENC_ERR_RESOURCE_NOT_REGISTERED";
        case NV_ENC_ERR_RESOURCE_NOT_MAPPED: return "NV_ENC_ERR_RESOURCE_NOT_MAPPED";
        default: return "NVENCSTATUS(unknown)";
    }
}

// Owns the driver DLL and the function table.
class NvencLibrary {
public:
    static Result<std::unique_ptr<NvencLibrary>> Load(NvencProbe* probe = nullptr) {
        std::unique_ptr<NvencLibrary> lib(new NvencLibrary());
        // System32 only: never pick up a planted DLL from the working directory.
        lib->module_ = ::LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!lib->module_) {
            return MakeError(ErrorCode::NotSupported,
                             "nvEncodeAPI64.dll not found: no NVIDIA display driver with NVENC is installed",
                             static_cast<long>(::GetLastError()));
        }
        if (probe) probe->libraryLoaded = true;
        auto getMax = reinterpret_cast<PfnGetMaxVersion>(::GetProcAddress(lib->module_, "NvEncodeAPIGetMaxSupportedVersion"));
        auto create = reinterpret_cast<PfnCreateInstance>(::GetProcAddress(lib->module_, "NvEncodeAPICreateInstance"));
        if (!getMax || !create) return MakeError(ErrorCode::NotSupported, "nvEncodeAPI64.dll is missing required exports");

        uint32_t maxVersion = 0;
        if (getMax(&maxVersion) != NV_ENC_SUCCESS) return MakeError(ErrorCode::NotSupported, "NvEncodeAPIGetMaxSupportedVersion failed");
        const uint32_t driverMajor = maxVersion >> 4, driverMinor = maxVersion & 0xF;
        if (probe) {
            probe->driverMaxApiMajor = driverMajor;
            probe->driverMaxApiMinor = driverMinor;
        }
        const uint32_t required = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
        if (maxVersion < required) {
            return MakeError(ErrorCode::NotSupported,
                             std::format("NVIDIA driver supports NVENC API {}.{} but OrbitStream needs {}.{}: update the driver",
                                         driverMajor, driverMinor, NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION));
        }
        lib->api_.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        if (const auto st = create(&lib->api_); st != NV_ENC_SUCCESS) {
            return MakeError(ErrorCode::NotSupported, std::format("NvEncodeAPICreateInstance: {}", StatusName(st)), st);
        }
        return lib;
    }
    ~NvencLibrary() {
        if (module_) ::FreeLibrary(module_);
    }
    const NV_ENCODE_API_FUNCTION_LIST& Api() const { return api_; }

private:
    NvencLibrary() = default;
    HMODULE module_ = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api_{};
};

Result<void*> OpenSession(const NvencLibrary& lib, ID3D11Device* device) {
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS p{};
    p.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    p.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    p.device = device;
    p.apiVersion = NVENCAPI_VERSION;
    void* encoder = nullptr;
    const auto st = lib.Api().nvEncOpenEncodeSessionEx(&p, &encoder);
    if (st != NV_ENC_SUCCESS) {
        if (encoder) lib.Api().nvEncDestroyEncoder(encoder);
        return MakeError(ErrorCode::NotSupported,
                         std::format("nvEncOpenEncodeSessionEx: {} (GPU without NVENC, or all sessions in use)",
                                     StatusName(st)),
                         st);
    }
    return encoder;
}

GUID CodecGuid(VideoCodec c) {
    switch (c) {
        case VideoCodec::H264: return NV_ENC_CODEC_H264_GUID;
        case VideoCodec::HEVC: return NV_ENC_CODEC_HEVC_GUID;
        case VideoCodec::AV1: return NV_ENC_CODEC_AV1_GUID;
    }
    return NV_ENC_CODEC_H264_GUID;
}

GUID PresetGuid(std::uint32_t p) {
    switch (p) {
        case 1: return NV_ENC_PRESET_P1_GUID;
        case 2: return NV_ENC_PRESET_P2_GUID;
        case 4: return NV_ENC_PRESET_P4_GUID;
        case 5: return NV_ENC_PRESET_P5_GUID;
        case 6: return NV_ENC_PRESET_P6_GUID;
        case 7: return NV_ENC_PRESET_P7_GUID;
        default: return NV_ENC_PRESET_P3_GUID;
    }
}

int QueryCap(const NvencLibrary& lib, void* enc, const GUID& codec, NV_ENC_CAPS cap) {
    NV_ENC_CAPS_PARAM p{};
    p.version = NV_ENC_CAPS_PARAM_VER;
    p.capsToQuery = cap;
    int value = 0;
    if (lib.Api().nvEncGetEncodeCaps(enc, codec, &p, &value) != NV_ENC_SUCCESS) return 0;
    return value;
}

}  // namespace

NvencProbe ProbeNvenc(ID3D11Device* device) {
    NvencProbe probe;
    probe.headerApiMajor = NVENCAPI_MAJOR_VERSION;
    probe.headerApiMinor = NVENCAPI_MINOR_VERSION;
    auto lib = NvencLibrary::Load(&probe);
    if (!lib) {
        probe.error = lib.error().message;
        return probe;
    }
    auto enc = OpenSession(**lib, device);
    if (!enc) {
        probe.error = enc.error().message;
        return probe;
    }
    probe.sessionOpened = true;
    const auto& api = (*lib)->Api();
    uint32_t count = 0;
    api.nvEncGetEncodeGUIDCount(*enc, &count);
    std::vector<GUID> guids(count);
    uint32_t got = 0;
    if (count) api.nvEncGetEncodeGUIDs(*enc, guids.data(), count, &got);
    guids.resize(got);

    for (VideoCodec c : {VideoCodec::H264, VideoCodec::HEVC, VideoCodec::AV1}) {
        NvencCodecCaps caps;
        caps.codec = c;
        const GUID g = CodecGuid(c);
        for (const auto& x : guids) caps.supported |= (x == g);
        if (caps.supported) {
            caps.maxWidth = static_cast<std::uint32_t>(QueryCap(**lib, *enc, g, NV_ENC_CAPS_WIDTH_MAX));
            caps.maxHeight = static_cast<std::uint32_t>(QueryCap(**lib, *enc, g, NV_ENC_CAPS_HEIGHT_MAX));
            caps.maxBFrames = static_cast<std::uint32_t>(QueryCap(**lib, *enc, g, NV_ENC_CAPS_NUM_MAX_BFRAMES));
            caps.tenBit = QueryCap(**lib, *enc, g, NV_ENC_CAPS_SUPPORT_10BIT_ENCODE) != 0;
            caps.yuv444 = QueryCap(**lib, *enc, g, NV_ENC_CAPS_SUPPORT_YUV444_ENCODE) != 0;
            caps.lossless = QueryCap(**lib, *enc, g, NV_ENC_CAPS_SUPPORT_LOSSLESS_ENCODE) != 0;
            caps.intraRefresh = QueryCap(**lib, *enc, g, NV_ENC_CAPS_SUPPORT_INTRA_REFRESH) != 0;
            caps.asyncEncode = QueryCap(**lib, *enc, g, NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT) != 0;
            caps.encoderEngines = static_cast<std::uint32_t>(QueryCap(**lib, *enc, g, NV_ENC_CAPS_NUM_ENCODER_ENGINES));
        }
        probe.codecs.push_back(caps);
    }
    api.nvEncDestroyEncoder(*enc);
    return probe;
}

// ---------------------------------------------------------------------------

struct NvencEncoder::Impl {
    std::unique_ptr<NvencLibrary> lib;
    void* encoder = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11Texture2D> input;
    NV_ENC_REGISTERED_PTR registered = nullptr;
    NV_ENC_OUTPUT_PTR bitstream = nullptr;
    NV_ENC_INITIALIZE_PARAMS init{};
    NV_ENC_CONFIG config{};

    const NV_ENCODE_API_FUNCTION_LIST& Api() const { return lib->Api(); }

    Error Fail(NVENCSTATUS st, std::string_view what) const {
        std::string detail;
        if (encoder && Api().nvEncGetLastErrorString) {
            if (const char* s = Api().nvEncGetLastErrorString(encoder); s && *s) detail = std::format(" — {}", s);
        }
        return Error{ErrorCode::Internal, std::format("{}: {}{}", what, StatusName(st), detail), static_cast<long>(st)};
    }

    ~Impl() {
        if (!encoder) return;
        if (bitstream) Api().nvEncDestroyBitstreamBuffer(encoder, bitstream);
        if (registered) Api().nvEncUnregisterResource(encoder, registered);
        Api().nvEncDestroyEncoder(encoder);
    }
};

NvencEncoder::NvencEncoder(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
NvencEncoder::~NvencEncoder() = default;

Result<std::unique_ptr<NvencEncoder>> NvencEncoder::Create(ID3D11Device* device, const EncoderSettings& s) {
    auto impl = std::make_unique<Impl>();
    impl->device = device;
    auto lib = NvencLibrary::Load();
    if (!lib) return std::unexpected(lib.error());
    impl->lib = std::move(*lib);
    auto enc = OpenSession(*impl->lib, device);
    if (!enc) return std::unexpected(enc.error());
    impl->encoder = *enc;
    const auto& api = impl->Api();

    const GUID codec = CodecGuid(s.codec);
    const char* codecName = s.codec == VideoCodec::HEVC ? "hevc" : s.codec == VideoCodec::AV1 ? "av1" : "h264";
    {  // R7.0: the GPU must list the codec (NvEncGetEncodeGUIDs); never assume HEVC / AV1.
        uint32_t count = 0, got = 0;
        api.nvEncGetEncodeGUIDCount(impl->encoder, &count);
        std::vector<GUID> guids(count);
        if (count) api.nvEncGetEncodeGUIDs(impl->encoder, guids.data(), count, &got);
        bool listed = false;
        for (std::uint32_t i = 0; i < got; ++i) listed |= guids[i] == codec;
        if (!listed) return MakeError(ErrorCode::NotSupported, std::format("NVENC on this GPU does not support {}", codecName));
    }
    const int maxW = QueryCap(*impl->lib, impl->encoder, codec, NV_ENC_CAPS_WIDTH_MAX);
    const int maxH = QueryCap(*impl->lib, impl->encoder, codec, NV_ENC_CAPS_HEIGHT_MAX);
    if (maxW <= 0 || static_cast<int>(s.width) > maxW || static_cast<int>(s.height) > maxH) {
        return MakeError(ErrorCode::NotSupported,
                         std::format("NVENC {} does not support {}x{} on this GPU (max {}x{})", codecName, s.width, s.height, maxW, maxH));
    }

    NV_ENC_PRESET_CONFIG preset{};
    preset.version = NV_ENC_PRESET_CONFIG_VER;
    preset.presetCfg.version = NV_ENC_CONFIG_VER;
    // R8.1: >= 90 fps leaves 11.1 / 8.3 ms per frame, so the default P3 steps down to P1. Measured on the RTX 5070 at
    // 1080p120 / 40 Mbps with another NVENC session active, median p95 of 5 runs: P2 4.47 / 3.27 / 3.06 ms vs
    // P1 1.62 / 1.26 / 2.59 ms (H.264 / HEVC / AV1). An explicit P1 / P2 / P4+ is left alone.
    const std::uint32_t presetLevel = (s.fps >= 90 && s.preset == 3) ? 1u : s.preset;
    const GUID presetGuid = PresetGuid(presetLevel);
    if (auto st = api.nvEncGetEncodePresetConfigEx(impl->encoder, codec, presetGuid, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,
                                                   &preset);
        st != NV_ENC_SUCCESS) {
        return std::unexpected(impl->Fail(st, "nvEncGetEncodePresetConfigEx"));
    }

    NV_ENC_CONFIG& cfg = impl->config;
    cfg = preset.presetCfg;
    cfg.version = NV_ENC_CONFIG_VER;
    cfg.profileGUID = s.codec == VideoCodec::HEVC ? NV_ENC_HEVC_PROFILE_MAIN_GUID
                      : s.codec == VideoCodec::AV1 ? NV_ENC_AV1_PROFILE_MAIN_GUID
                                                   : NV_ENC_H264_PROFILE_HIGH_GUID;
    cfg.gopLength = s.keyframeIntervalFrames == 0 ? NVENC_INFINITE_GOPLENGTH : s.keyframeIntervalFrames;
    cfg.frameIntervalP = 1;  // IPPP: no B-frames, no reordering delay
    auto& rc = cfg.rcParams;
    rc.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    rc.averageBitRate = s.bitrateKbps * 1000;
    rc.maxBitRate = rc.averageBitRate;
    rc.vbvBufferSize = rc.averageBitRate / s.fps;  // ~one frame of VBV: bounded frame size, low latency
    rc.vbvInitialDelay = rc.vbvBufferSize;
    rc.multiPass = NV_ENC_MULTI_PASS_DISABLED;
    rc.enableLookahead = 0;
    rc.zeroReorderDelay = 1;
    // R5.4.1: single-frame VBV + CBR (above) is the ultra-low-latency setup; pin the I/P bit ratio to 1 (the
    // ULL default) so an on-demand IDR cannot spike past ~one frame budget and flood the UDP/VPN queues.
    rc.lowDelayKeyFrameScale = 1;
    bool intraRefresh = false;
    if (s.codec == VideoCodec::HEVC) {
        // R7.0 HEVC Main 8-bit NV12: same ULL / CBR / 1-frame VBV; VPS/SPS/PPS repeated on every IDR.
        auto& hevc = cfg.encodeCodecConfig.hevcConfig;
        hevc.idrPeriod = cfg.gopLength;
        hevc.repeatSPSPPS = 1;
        hevc.outputAUD = 0;
        hevc.sliceMode = 0;
        hevc.sliceModeData = 0;
        hevc.chromaFormatIDC = 1;
        hevc.inputBitDepth = NV_ENC_BIT_DEPTH_8;
        hevc.outputBitDepth = NV_ENC_BIT_DEPTH_8;
        auto& vui = hevc.hevcVUIParameters;
        vui.videoSignalTypePresentFlag = 1;
        vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        vui.videoFullRangeFlag = 0;
        vui.colourDescriptionPresentFlag = 1;
        vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    } else if (s.codec == VideoCodec::AV1) {
        // R7.0 AV1 Main 8-bit NV12: sequence header OBU repeated on every key frame.
        auto& av1 = cfg.encodeCodecConfig.av1Config;
        av1.idrPeriod = cfg.gopLength;
        av1.repeatSeqHdr = 1;
        av1.disableSeqHdr = 0;
        av1.outputAnnexBFormat = 0;  // low-overhead OBU stream (what Media Foundation's AV1 decoder takes)
        av1.chromaFormatIDC = 1;
        av1.inputBitDepth = NV_ENC_BIT_DEPTH_8;
        av1.outputBitDepth = NV_ENC_BIT_DEPTH_8;
        av1.colorPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        av1.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        av1.matrixCoefficients = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        av1.colorRange = 0;
    } else {
    auto& h264 = cfg.encodeCodecConfig.h264Config;
    h264.idrPeriod = cfg.gopLength;
    h264.repeatSPSPPS = 1;  // every IDR is self-contained (client can join / recover at any keyframe)
    h264.outputAUD = 0;
    h264.sliceMode = 0;
    h264.sliceModeData = 0;
    // R5.4.1: optional periodic intra-refresh (off by default; not verified on Ivy Bridge DXVA decoding).
    if (s.intraRefresh) {
        if (QueryCap(*impl->lib, impl->encoder, codec, NV_ENC_CAPS_SUPPORT_INTRA_REFRESH) != 0) {
            intraRefresh = true;
            h264.enableIntraRefresh = 1;
            h264.singleSliceIntraRefresh = 1;           // keep one slice per frame for the client decoder
            h264.intraRefreshPeriod = s.fps * 2;        // a refresh wave every ~2 s
            h264.intraRefreshCnt = std::max(1u, s.fps / 4);  // spread over ~250 ms
        } else {
            ORBIT_LOG_WARN("encoder", "nvenc_intra_refresh requested but not supported by this GPU; ignored");
        }
    }
    h264.chromaFormatIDC = 1;
    auto& vui = h264.h264VUIParameters;
    vui.videoSignalTypePresentFlag = 1;
    vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
    vui.videoFullRangeFlag = 0;
    vui.colourDescriptionPresentFlag = 1;
    vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
    vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
    vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    }  // H.264

    NV_ENC_INITIALIZE_PARAMS& init = impl->init;
    init.version = NV_ENC_INITIALIZE_PARAMS_VER;
    init.encodeGUID = codec;
    init.presetGUID = presetGuid;
    init.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    init.encodeWidth = init.darWidth = init.maxEncodeWidth = s.width;
    init.encodeHeight = init.darHeight = init.maxEncodeHeight = s.height;
    init.frameRateNum = s.fps;
    init.frameRateDen = 1;
    init.enablePTD = 1;
    init.enableEncodeAsync = 0;
    init.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    init.encodeConfig = &impl->config;
    if (auto st = api.nvEncInitializeEncoder(impl->encoder, &init); st != NV_ENC_SUCCESS) {
        return std::unexpected(impl->Fail(st, "nvEncInitializeEncoder"));
    }

    // Encoder-owned NV12 input surface (render target so the video processor can write it).
    auto tex = platform::CreateTexture2D(device, s.width, s.height, DXGI_FORMAT_NV12, D3D11_BIND_RENDER_TARGET);
    if (!tex) return std::unexpected(tex.error());
    impl->input = std::move(*tex);

    NV_ENC_REGISTER_RESOURCE reg{};
    reg.version = NV_ENC_REGISTER_RESOURCE_VER;
    reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    reg.resourceToRegister = impl->input.Get();
    reg.width = s.width;
    reg.height = s.height;
    reg.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    reg.bufferUsage = NV_ENC_INPUT_IMAGE;
    if (auto st = api.nvEncRegisterResource(impl->encoder, &reg); st != NV_ENC_SUCCESS) {
        return std::unexpected(impl->Fail(st, "nvEncRegisterResource"));
    }
    impl->registered = reg.registeredResource;

    NV_ENC_CREATE_BITSTREAM_BUFFER bs{};
    bs.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    if (auto st = api.nvEncCreateBitstreamBuffer(impl->encoder, &bs); st != NV_ENC_SUCCESS) {
        return std::unexpected(impl->Fail(st, "nvEncCreateBitstreamBuffer"));
    }
    impl->bitstream = bs.bitstreamBuffer;

    ORBIT_LOG_INFO("encoder", "NVENC initialised codec={} size={}x{} fps={} bitrate_kbps={} gop={} preset=P{} tuning=ultra_low_latency rc=cbr vbv=1-frame keyScale=1 intraRefresh={}",
                   codecName, s.width, s.height, s.fps, s.bitrateKbps,
                   s.keyframeIntervalFrames == 0 ? std::string("infinite") : std::to_string(s.keyframeIntervalFrames),
                   presetLevel < 1 || presetLevel > 7 ? 3 : presetLevel, intraRefresh ? "on" : "off");
    std::unique_ptr<NvencEncoder> result(new NvencEncoder(std::move(impl)));
    result->settings_ = s;
    return result;
}

ID3D11Texture2D* NvencEncoder::InputTexture() const noexcept { return impl_->input.Get(); }

Status NvencEncoder::Encode(std::uint64_t frameNumber, std::int64_t captureUs, bool forceKeyframe, EncodedFrame& out) {
    const auto& api = impl_->Api();
    out.encodeStartUs = NowUs();

    NV_ENC_MAP_INPUT_RESOURCE map{};
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = impl_->registered;
    if (auto st = api.nvEncMapInputResource(impl_->encoder, &map); st != NV_ENC_SUCCESS) {
        return std::unexpected(impl_->Fail(st, "nvEncMapInputResource"));
    }

    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputBuffer = map.mappedResource;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.inputWidth = settings_.width;
    pic.inputHeight = settings_.height;
    pic.outputBitstream = impl_->bitstream;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.frameIdx = static_cast<uint32_t>(frameNumber);
    pic.inputTimeStamp = static_cast<uint64_t>(captureUs);
    if (forceKeyframe) pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;

    const auto encSt = api.nvEncEncodePicture(impl_->encoder, &pic);
    if (encSt != NV_ENC_SUCCESS) {
        api.nvEncUnmapInputResource(impl_->encoder, map.mappedResource);
        return std::unexpected(impl_->Fail(encSt, "nvEncEncodePicture"));
    }

    NV_ENC_LOCK_BITSTREAM lock{};
    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = impl_->bitstream;
    lock.doNotWait = 0;
    const auto lockSt = api.nvEncLockBitstream(impl_->encoder, &lock);
    if (lockSt != NV_ENC_SUCCESS) {
        api.nvEncUnmapInputResource(impl_->encoder, map.mappedResource);
        return std::unexpected(impl_->Fail(lockSt, "nvEncLockBitstream"));
    }
    const auto* bytes = static_cast<const std::uint8_t*>(lock.bitstreamBufferPtr);
    out.data.assign(bytes, bytes + lock.bitstreamSizeInBytes);
    out.keyframe = lock.pictureType == NV_ENC_PIC_TYPE_IDR || lock.pictureType == NV_ENC_PIC_TYPE_I;
    api.nvEncUnlockBitstream(impl_->encoder, impl_->bitstream);
    api.nvEncUnmapInputResource(impl_->encoder, map.mappedResource);

    out.frameNumber = frameNumber;
    out.captureUs = captureUs;
    out.width = settings_.width;
    out.height = settings_.height;
    out.encodeEndUs = NowUs();
    return Ok();
}

Status NvencEncoder::SetBitrate(std::uint32_t kbps) {
    if (kbps < 500 || kbps > 150'000) return MakeError(ErrorCode::InvalidArgument, "bitrate out of range");
    impl_->config.rcParams.averageBitRate = kbps * 1000;
    impl_->config.rcParams.maxBitRate = kbps * 1000;
    impl_->config.rcParams.vbvBufferSize = kbps * 1000 / settings_.fps;
    impl_->config.rcParams.vbvInitialDelay = impl_->config.rcParams.vbvBufferSize;
    NV_ENC_RECONFIGURE_PARAMS re{};
    re.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    re.reInitEncodeParams = impl_->init;
    re.reInitEncodeParams.encodeConfig = &impl_->config;
    re.resetEncoder = 0;
    re.forceIDR = 0;
    if (auto st = impl_->Api().nvEncReconfigureEncoder(impl_->encoder, &re); st != NV_ENC_SUCCESS) {
        return std::unexpected(impl_->Fail(st, "nvEncReconfigureEncoder"));
    }
    settings_.bitrateKbps = kbps;
    return Ok();
}

}  // namespace orbit::encoder
