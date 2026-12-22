#include "platform/ImageWic.h"

#include <windows.h>
#include <objidl.h>
#include <wincodec.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <span>

#include "platform/Win32.h"

namespace orbit::platform {
namespace {

bool LooksLikePng(std::span<const std::uint8_t> data) noexcept {
    static constexpr std::array<std::uint8_t, 8> kSig{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    return data.size() >= kSig.size() && std::equal(kSig.begin(), kSig.end(), data.begin());
}

Result<std::vector<std::uint8_t>> EncodeBitmapToPng(IWICImagingFactory* factory, IWICBitmapSource* source) {
    ComPtr<IStream> stream;
    ORBIT_HR(::CreateStreamOnHGlobal(nullptr, TRUE, &stream), "CreateStreamOnHGlobal");
    ComPtr<IWICBitmapEncoder> encoder;
    ORBIT_HR(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder), "CreateEncoder(PNG)");
    ORBIT_HR(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache), "IWICBitmapEncoder::Initialize");

    ComPtr<IWICBitmapFrameEncode> frame;
    ORBIT_HR(encoder->CreateNewFrame(&frame, nullptr), "IWICBitmapEncoder::CreateNewFrame");
    ORBIT_HR(frame->Initialize(nullptr), "IWICBitmapFrameEncode::Initialize");

    UINT w = 0, h = 0;
    ORBIT_HR(source->GetSize(&w, &h), "IWICBitmapSource::GetSize");
    ORBIT_HR(frame->SetSize(w, h), "IWICBitmapFrameEncode::SetSize");
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    ORBIT_HR(frame->SetPixelFormat(&fmt), "IWICBitmapFrameEncode::SetPixelFormat");
    ORBIT_HR(frame->WriteSource(source, nullptr), "IWICBitmapFrameEncode::WriteSource");
    ORBIT_HR(frame->Commit(), "IWICBitmapFrameEncode::Commit");
    ORBIT_HR(encoder->Commit(), "IWICBitmapEncoder::Commit");

    STATSTG stat{};
    ORBIT_HR(stream->Stat(&stat, STATFLAG_NONAME), "IStream::Stat");
    if (stat.cbSize.QuadPart == 0 || stat.cbSize.QuadPart > 16ull * 1024 * 1024) {
        return MakeError(ErrorCode::Internal, "encoded PNG size out of bounds");
    }
    LARGE_INTEGER zero{};
    ORBIT_HR(stream->Seek(zero, STREAM_SEEK_SET, nullptr), "IStream::Seek");
    std::vector<std::uint8_t> out(static_cast<std::size_t>(stat.cbSize.QuadPart));
    ULONG readBytes = 0;
    ORBIT_HR(stream->Read(out.data(), static_cast<ULONG>(out.size()), &readBytes), "IStream::Read");
    out.resize(readBytes);
    return out;
}

}  // namespace

Result<std::vector<std::uint8_t>> LoadAndNormalizeCoverPng(const std::filesystem::path& imagePath, std::size_t maxBytes) {
    if (maxBytes < 1024) return MakeError(ErrorCode::InvalidArgument, "maxBytes too small");
    std::ifstream in(imagePath, std::ios::binary);
    if (!in) return MakeError(ErrorCode::IoError, "cannot open artwork file");
    std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (raw.empty()) return MakeError(ErrorCode::InvalidArgument, "artwork file is empty");
    if (raw.size() > 32ull * 1024 * 1024) return MakeError(ErrorCode::InvalidArgument, "artwork file exceeds 32 MiB limit");

    if (LooksLikePng(raw) && raw.size() <= maxBytes) {
        return raw;
    }

    ComScope com;
    ComPtr<IWICImagingFactory> factory;
    ORBIT_HR(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)),
             "CoCreateInstance(WICImagingFactory)");

    ComPtr<IWICStream> inStream;
    ORBIT_HR(factory->CreateStream(&inStream), "IWICImagingFactory::CreateStream");
    ORBIT_HR(inStream->InitializeFromMemory(raw.data(), static_cast<DWORD>(raw.size())), "IWICStream::InitializeFromMemory");

    ComPtr<IWICBitmapDecoder> decoder;
    ORBIT_HR(factory->CreateDecoderFromStream(inStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder),
             "CreateDecoderFromStream");
    ComPtr<IWICBitmapFrameDecode> frame;
    ORBIT_HR(decoder->GetFrame(0, &frame), "IWICBitmapDecoder::GetFrame");

    ComPtr<IWICFormatConverter> converted;
    ORBIT_HR(factory->CreateFormatConverter(&converted), "CreateFormatConverter");
    ORBIT_HR(converted->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom),
             "IWICFormatConverter::Initialize");

    UINT srcW = 0, srcH = 0;
    ORBIT_HR(converted->GetSize(&srcW, &srcH), "GetSize");
    if (srcW == 0 || srcH == 0) return MakeError(ErrorCode::InvalidArgument, "artwork image has zero dimensions");

    static constexpr std::array<UINT, 6> kMaxDims{320, 256, 192, 144, 112, 80};
    for (UINT maxDim : kMaxDims) {
        const UINT longer = std::max(srcW, srcH);
        UINT dstW = srcW, dstH = srcH;
        if (longer > maxDim) {
            dstW = std::max<UINT>(1, static_cast<UINT>((static_cast<std::uint64_t>(srcW) * maxDim) / longer));
            dstH = std::max<UINT>(1, static_cast<UINT>((static_cast<std::uint64_t>(srcH) * maxDim) / longer));
        }

        ComPtr<IWICBitmapScaler> scaler;
        ORBIT_HR(factory->CreateBitmapScaler(&scaler), "CreateBitmapScaler");
        ORBIT_HR(scaler->Initialize(converted.Get(), dstW, dstH, WICBitmapInterpolationModeFant), "IWICBitmapScaler::Initialize");
        auto encoded = EncodeBitmapToPng(factory.Get(), scaler.Get());
        if (!encoded) return std::unexpected(encoded.error());
        if (encoded->size() <= maxBytes) return encoded;
    }

    return MakeError(ErrorCode::InvalidArgument,
                     std::format("artwork could not be compressed under {} bytes", maxBytes));
}

}  // namespace orbit::platform
