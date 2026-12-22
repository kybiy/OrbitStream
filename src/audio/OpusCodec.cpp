#include "audio/OpusCodec.h"

#include <opus/opus.h>

#include <format>

namespace orbit::audio {

struct OpusAudioEncoder::Impl {
    OpusEncoder* enc = nullptr;
    ~Impl() {
        if (enc) opus_encoder_destroy(enc);
    }
};

OpusAudioEncoder::~OpusAudioEncoder() = default;

Result<std::unique_ptr<OpusAudioEncoder>> OpusAudioEncoder::Create(std::uint32_t bitrateBps) {
    int err = OPUS_OK;
    OpusEncoder* raw = opus_encoder_create(kOpusSampleRate, kOpusChannels, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
    if (!raw || err != OPUS_OK) {
        if (raw) opus_encoder_destroy(raw);
        return MakeError(ErrorCode::Internal, std::format("opus_encoder_create failed ({})", err));
    }
    opus_encoder_ctl(raw, OPUS_SET_BITRATE(static_cast<opus_int32>(bitrateBps)));
    opus_encoder_ctl(raw, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));

    std::unique_ptr<OpusAudioEncoder> out(new OpusAudioEncoder());
    out->impl_ = std::make_unique<Impl>();
    out->impl_->enc = raw;
    return out;
}

Result<std::vector<std::uint8_t>> OpusAudioEncoder::Encode(std::span<const float> pcm) {
    if (pcm.size() != kOpusFrameSamplesPerChannel * kOpusChannels) {
        return MakeError(ErrorCode::InvalidArgument, "Opus frame must contain 1920 interleaved stereo float32 samples");
    }
    std::vector<std::uint8_t> packet(4000);
    const opus_int32 n = opus_encode_float(impl_->enc, pcm.data(), static_cast<int>(kOpusFrameSamplesPerChannel),
                                           packet.data(), static_cast<opus_int32>(packet.size()));
    if (n < 0) return MakeError(ErrorCode::Internal, std::format("opus_encode_float failed ({})", n));
    packet.resize(static_cast<std::size_t>(n));
    return packet;
}

// ---------------------------------------------------------------------------

struct OpusAudioDecoder::Impl {
    OpusDecoder* dec = nullptr;
    ~Impl() {
        if (dec) opus_decoder_destroy(dec);
    }
};

OpusAudioDecoder::~OpusAudioDecoder() = default;

Result<std::unique_ptr<OpusAudioDecoder>> OpusAudioDecoder::Create() {
    int err = OPUS_OK;
    OpusDecoder* raw = opus_decoder_create(kOpusSampleRate, kOpusChannels, &err);
    if (!raw || err != OPUS_OK) {
        if (raw) opus_decoder_destroy(raw);
        return MakeError(ErrorCode::Internal, std::format("opus_decoder_create failed ({})", err));
    }
    std::unique_ptr<OpusAudioDecoder> out(new OpusAudioDecoder());
    out->impl_ = std::make_unique<Impl>();
    out->impl_->dec = raw;
    return out;
}

Result<std::vector<float>> OpusAudioDecoder::Decode(std::span<const std::uint8_t> packet) {
    if (packet.empty()) return MakeError(ErrorCode::InvalidArgument, "empty Opus packet");
    std::vector<float> pcm(kOpusFrameSamplesPerChannel * kOpusChannels);
    const int n = opus_decode_float(impl_->dec, packet.data(), static_cast<opus_int32>(packet.size()), pcm.data(),
                                    static_cast<int>(kOpusFrameSamplesPerChannel), 0);
    if (n < 0) return MakeError(ErrorCode::ProtocolError, std::format("opus_decode_float failed ({})", n));
    pcm.resize(static_cast<std::size_t>(n) * kOpusChannels);
    return pcm;
}

}  // namespace orbit::audio
