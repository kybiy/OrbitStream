#include "network/Protocol.h"

#include <cstring>
#include <format>

namespace orbit::net {
namespace {

class Writer {
public:
    void U8(std::uint8_t v) { out_.push_back(v); }
    void U16(std::uint16_t v) { Raw(&v, 2); }
    void U32(std::uint32_t v) { Raw(&v, 4); }
    void U64(std::uint64_t v) { Raw(&v, 8); }
    void I16(std::int16_t v) { Raw(&v, 2); }
    void I32(std::int32_t v) { Raw(&v, 4); }
    void I64(std::int64_t v) { Raw(&v, 8); }
    void Bytes(std::span<const std::uint8_t> b) { out_.insert(out_.end(), b.begin(), b.end()); }
    std::vector<std::uint8_t> Take() { return std::move(out_); }

private:
    void Raw(const void* p, std::size_t n) {  // x64 Windows is little-endian
        const auto* b = static_cast<const std::uint8_t*>(p);
        out_.insert(out_.end(), b, b + n);
    }
    std::vector<std::uint8_t> out_;
};

class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> p) : p_(p) {}
    bool U8(std::uint8_t& v) { return Raw(&v, 1); }
    bool U16(std::uint16_t& v) { return Raw(&v, 2); }
    bool U32(std::uint32_t& v) { return Raw(&v, 4); }
    bool U64(std::uint64_t& v) { return Raw(&v, 8); }
    bool I16(std::int16_t& v) { return Raw(&v, 2); }
    bool I32(std::int32_t& v) { return Raw(&v, 4); }
    bool I64(std::int64_t& v) { return Raw(&v, 8); }
    template <std::size_t N>
    bool Bytes(std::array<std::uint8_t, N>& a) { return Raw(a.data(), N); }
    [[nodiscard]] std::size_t Remaining() const { return p_.size() - pos_; }
    [[nodiscard]] std::span<const std::uint8_t> Rest() const { return p_.subspan(pos_); }

private:
    bool Raw(void* dst, std::size_t n) {
        if (Remaining() < n) return false;
        std::memcpy(dst, p_.data() + pos_, n);
        pos_ += n;
        return true;
    }
    std::span<const std::uint8_t> p_;
    std::size_t pos_ = 0;
};

std::unexpected<Error> Malformed(std::string_view what) {
    return MakeError(ErrorCode::ProtocolError, std::format("malformed {} message", what));
}

}  // namespace

bool IsKnownType(std::uint8_t t) noexcept { return (t >= 1 && t <= 23) || (t >= 64 && t <= 68); }

std::uint32_t MaxPayloadFor(MessageType type) noexcept {
    switch (type) {
        case MessageType::VideoFrame: return kMaxVideoPayload;
        case MessageType::GameCatalog: return kMaxCatalogPayload;
        case MessageType::AudioFrame: return kMaxAudioPayload;
        default: return kMaxControlPayload;
    }
}

std::string_view ToString(GameSessionState s) noexcept {
    switch (s) {
        case GameSessionState::Disconnected: return "Disconnected";
        case GameSessionState::Authenticating: return "Authenticating";
        case GameSessionState::GameSelection: return "Game selection";
        case GameSessionState::LaunchingGame: return "Launching game";
        case GameSessionState::WaitingForGameWindow: return "Waiting for game window";
        case GameSessionState::Playing: return "Playing";
        case GameSessionState::Paused: return "Paused";
        case GameSessionState::GameClosed: return "Game closed";
        case GameSessionState::ReturningToLibrary: return "Returning to library";
    }
    return "Unknown";
}

std::string_view ToString(SessionError e) noexcept {
    switch (e) {
        case SessionError::None: return "none";
        case SessionError::LaunchFailed: return "launch-failed";
        case SessionError::WindowTimeout: return "window-timeout";
        case SessionError::CaptureFailed: return "capture-failed";
        case SessionError::GameExited: return "game-exited";
        case SessionError::GameCrashed: return "game-crashed";
        case SessionError::AudioUnavailable: return "audio-unavailable";
        case SessionError::NotAuthorized: return "not-authorized";
        case SessionError::StoppedByUser: return "stopped-by-user";
        case SessionError::HostError: return "host-error";
        case SessionError::WaitingForElevation: return "waiting-for-elevation";
        case SessionError::ElevationRefused: return "elevation-refused";
        case SessionError::ElevatedGameUipi: return "elevated-game-uipi";
        case SessionError::CloseRejectedByHostPolicy: return "close-rejected-by-host-policy";
    }
    return "unknown";
}

std::array<std::uint8_t, kHeaderSize> EncodeHeader(const MessageHeader& h) {
    std::array<std::uint8_t, kHeaderSize> b{};
    std::memcpy(&b[0], &kMagic, 4);
    b[4] = kProtocolVersion;
    b[5] = static_cast<std::uint8_t>(h.type);
    std::memcpy(&b[6], &h.flags, 2);
    std::memcpy(&b[8], &h.payloadLength, 4);
    std::memcpy(&b[12], &h.sequence, 4);
    return b;
}

Result<MessageHeader> DecodeHeader(std::span<const std::uint8_t> b, std::uint32_t expectedSequence) {
    if (b.size() < kHeaderSize) return MakeError(ErrorCode::ProtocolError, "short header");
    std::uint32_t magic = 0;
    std::memcpy(&magic, &b[0], 4);
    if (magic != kMagic) return MakeError(ErrorCode::ProtocolError, "bad magic (not an OrbitStream peer)");
    if (b[4] != kProtocolVersion) {
        return MakeError(ErrorCode::ProtocolError,
                         std::format("unsupported protocol version {} (this build speaks v{}); update both OrbitStream Host "
                                     "and Client to the same release",
                                     b[4], kProtocolVersion));
    }
    if (!IsKnownType(b[5]) && !IsRetiredType(b[5])) return MakeError(ErrorCode::ProtocolError, std::format("unknown message type {}", b[5]));
    MessageHeader h;
    h.type = static_cast<MessageType>(b[5]);
    std::memcpy(&h.flags, &b[6], 2);
    std::memcpy(&h.payloadLength, &b[8], 4);
    std::memcpy(&h.sequence, &b[12], 4);
    if (h.flags != 0) return MakeError(ErrorCode::ProtocolError, "reserved flags must be zero");
    if (h.payloadLength > MaxPayloadFor(h.type)) {
        return MakeError(ErrorCode::ProtocolError, std::format("payload of {} bytes exceeds limit", h.payloadLength));
    }
    if (h.sequence != expectedSequence) {
        return MakeError(ErrorCode::ProtocolError,
                         std::format("sequence {} (expected {}): replayed, reordered or injected message", h.sequence,
                                     expectedSequence));
    }
    return h;
}

Status MessageParser::Feed(std::span<const std::uint8_t> bytes) {
    if (failed_) return MakeError(ErrorCode::ProtocolError, "parser is in failed state");
    // Compact consumed bytes before growing so memory stays bounded.
    if (offset_ > 0 && offset_ >= buffer_.size() / 2) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(offset_));
        offset_ = 0;
    }
    if (Buffered() + bytes.size() > kHeaderSize + kMaxVideoPayload + 64 * 1024) {
        failed_ = true;
        return MakeError(ErrorCode::ResourceExhausted, "receive buffer limit exceeded");
    }
    buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());
    return Ok();
}

Result<std::optional<Message>> MessageParser::Next() {
    if (failed_) return MakeError(ErrorCode::ProtocolError, "parser is in failed state");
    for (;;) {
        if (!pending_) {
            if (Buffered() < kHeaderSize) return std::optional<Message>{};
            auto h = DecodeHeader(std::span(buffer_).subspan(offset_, kHeaderSize), expectedSequence_);
            if (!h) {
                failed_ = true;
                return std::unexpected(h.error());
            }
            pending_ = *h;
            offset_ += kHeaderSize;
        }
        if (Buffered() < pending_->payloadLength) return std::optional<Message>{};
        Message m;
        m.header = *pending_;
        const auto begin = buffer_.begin() + static_cast<std::ptrdiff_t>(offset_);
        m.payload.assign(begin, begin + pending_->payloadLength);
        offset_ += pending_->payloadLength;
        pending_.reset();
        ++expectedSequence_;
        if (offset_ == buffer_.size()) {
            buffer_.clear();
            offset_ = 0;
        }
        if (IsRetiredType(static_cast<std::uint8_t>(m.header.type))) continue;
        return std::optional<Message>(std::move(m));
    }
}

// ---- payload codecs --------------------------------------------------------

std::vector<std::uint8_t> Encode(const HelloMsg& m) {
    Writer w;
    w.U16(m.protocolVersion);
    w.Bytes(m.clientNonce);
    w.Bytes(m.deviceId);
    w.U8(static_cast<std::uint8_t>(m.clientName.size()));
    w.Bytes(std::span(reinterpret_cast<const std::uint8_t*>(m.clientName.data()), m.clientName.size()));
    return w.Take();
}

Result<HelloMsg> DecodeHello(std::span<const std::uint8_t> p) {
    Reader r(p);
    HelloMsg m;
    std::uint8_t len = 0;
    if (!r.U16(m.protocolVersion) || !r.Bytes(m.clientNonce) || !r.Bytes(m.deviceId) || !r.U8(len)) return Malformed("Hello");
    if (len == 0 || len > 64 || r.Remaining() != len) return Malformed("Hello");
    const auto name = r.Rest();
    for (const auto c : name) {
        if (c < 0x20 || c > 0x7E) return Malformed("Hello (client name must be printable ASCII)");
    }
    m.clientName.assign(name.begin(), name.end());
    return m;
}

std::vector<std::uint8_t> Encode(const ChallengeMsg& m) {
    Writer w;
    w.Bytes(m.hostNonce);
    return w.Take();
}
Result<ChallengeMsg> DecodeChallenge(std::span<const std::uint8_t> p) {
    Reader r(p);
    ChallengeMsg m;
    if (!r.Bytes(m.hostNonce) || r.Remaining() != 0) return Malformed("Challenge");
    return m;
}

std::vector<std::uint8_t> Encode(const AuthResponseMsg& m) {
    Writer w;
    w.Bytes(m.proof);
    return w.Take();
}
Result<AuthResponseMsg> DecodeAuthResponse(std::span<const std::uint8_t> p) {
    Reader r(p);
    AuthResponseMsg m;
    if (!r.Bytes(m.proof) || r.Remaining() != 0) return Malformed("AuthResponse");
    return m;
}

std::vector<std::uint8_t> Encode(const AuthResultMsg& m) {
    Writer w;
    w.U8(static_cast<std::uint8_t>(m.status));
    w.Bytes(m.hostProof);
    return w.Take();
}
Result<AuthResultMsg> DecodeAuthResult(std::span<const std::uint8_t> p) {
    Reader r(p);
    AuthResultMsg m;
    std::uint8_t s = 0;
    if (!r.U8(s) || !r.Bytes(m.hostProof) || r.Remaining() != 0 || s > 7) return Malformed("AuthResult");
    m.status = static_cast<AuthStatus>(s);
    return m;
}

std::vector<std::uint8_t> Encode(const StreamConfigMsg& m) {
    Writer w;
    w.U8(m.codec);
    w.U16(m.width);
    w.U16(m.height);
    w.U16(m.fps);
    w.U32(m.bitrateKbps);
    w.U16(m.sourceWidth);
    w.U16(m.sourceHeight);
    if (m.hostDisplayWidth || m.hostDisplayHeight || m.hostDisplayRefreshHz || m.targetBitrateKbps ||
        m.currentBitrateKbps || m.flags) {
        w.U16(m.hostDisplayWidth);
        w.U16(m.hostDisplayHeight);
        w.U16(m.hostDisplayRefreshHz);
        w.U32(m.targetBitrateKbps);
        w.U32(m.currentBitrateKbps);
        w.U8(m.flags);
    }
    return w.Take();
}
Result<StreamConfigMsg> DecodeStreamConfig(std::span<const std::uint8_t> p) {
    Reader r(p);
    StreamConfigMsg m;
    if (!r.U8(m.codec) || !r.U16(m.width) || !r.U16(m.height) || !r.U16(m.fps) || !r.U32(m.bitrateKbps) ||
        !r.U16(m.sourceWidth) || !r.U16(m.sourceHeight)) {
        return Malformed("StreamConfig");
    }
    if (r.Remaining() != 0) {
        if (!r.U16(m.hostDisplayWidth) || !r.U16(m.hostDisplayHeight) || !r.U16(m.hostDisplayRefreshHz) ||
            !r.U32(m.targetBitrateKbps) || !r.U32(m.currentBitrateKbps) || !r.U8(m.flags) || r.Remaining() != 0) {
            return Malformed("StreamConfig (extension)");
        }
        if (m.hostDisplayWidth > 7680 || m.hostDisplayHeight > 4320 || m.hostDisplayRefreshHz > 360 ||
            m.targetBitrateKbps > 500000 || m.currentBitrateKbps > 500000) {
            return MakeError(ErrorCode::ProtocolError, "StreamConfig extension values out of range");
        }
    }
    if (m.codec < 1 || m.codec > 3 || m.width < 16 || m.height < 16 || m.width > 7680 || m.height > 4320 || m.fps == 0 || m.fps > 240) {
        return MakeError(ErrorCode::ProtocolError, "StreamConfig values out of range");
    }
    return m;
}

std::array<std::uint8_t, VideoFrameHeaderMsg::kSize> Encode(const VideoFrameHeaderMsg& m) {
    std::array<std::uint8_t, VideoFrameHeaderMsg::kSize> b{};
    std::memcpy(&b[0], &m.frameNumber, 8);
    std::memcpy(&b[8], &m.captureUs, 8);
    std::memcpy(&b[16], &m.sendUs, 8);
    b[24] = m.keyframe ? 1 : 0;
    return b;
}
Result<VideoFrameHeaderMsg> DecodeVideoFrameHeader(std::span<const std::uint8_t> p) {
    Reader r(p);
    VideoFrameHeaderMsg m;
    std::uint8_t flags = 0;
    if (!r.U64(m.frameNumber) || !r.I64(m.captureUs) || !r.I64(m.sendUs) || !r.U8(flags)) return Malformed("VideoFrame");
    if (flags > 1) return Malformed("VideoFrame (unknown flags)");
    if (r.Remaining() == 0) return Malformed("VideoFrame (empty bitstream)");
    m.keyframe = flags == 1;
    return m;
}

std::vector<std::uint8_t> Encode(const PingMsg& m) {
    Writer w;
    w.U32(m.id);
    w.I64(m.sendUs);
    return w.Take();
}
Result<PingMsg> DecodePing(std::span<const std::uint8_t> p) {
    Reader r(p);
    PingMsg m;
    if (!r.U32(m.id) || !r.I64(m.sendUs) || r.Remaining() != 0) return Malformed("Ping/Pong");
    return m;
}

std::vector<std::uint8_t> Encode(const ClientStatsMsg& m) {
    Writer w;
    w.U32(m.receivedFpsX100);
    w.U32(m.decodedFpsX100);
    w.U32(m.renderedFpsX100);
    w.U32(m.droppedFrames);
    w.U32(m.decodeUsAvg);
    w.U32(m.rttUs);
    return w.Take();
}
Result<ClientStatsMsg> DecodeClientStats(std::span<const std::uint8_t> p) {
    Reader r(p);
    ClientStatsMsg m;
    if (!r.U32(m.receivedFpsX100) || !r.U32(m.decodedFpsX100) || !r.U32(m.renderedFpsX100) || !r.U32(m.droppedFrames) ||
        !r.U32(m.decodeUsAvg) || !r.U32(m.rttUs) || r.Remaining() != 0) {
        return Malformed("ClientStats");
    }
    return m;
}

std::vector<std::uint8_t> EncodeU8(std::uint8_t value) { return {value}; }
Result<std::uint8_t> DecodeU8(std::span<const std::uint8_t> p, std::uint8_t maxValue) {
    if (p.size() != 1 || p[0] > maxValue) return Malformed("single-byte");
    return p[0];
}

std::vector<std::uint8_t> Encode(const InputEventMsg& m) {
    Writer w;
    w.U8(m.kind);
    w.U32(m.code);
    w.I32(m.x);
    w.I32(m.y);
    w.U8(m.pressed);
    if (m.generation) w.U64(m.generation);
    return w.Take();
}
Result<InputEventMsg> DecodeInputEvent(std::span<const std::uint8_t> p) {
    Reader r(p);
    InputEventMsg m;
    if (!r.U8(m.kind) || !r.U32(m.code) || !r.I32(m.x) || !r.I32(m.y) || !r.U8(m.pressed) ||
        (r.Remaining() && !r.U64(m.generation)) || r.Remaining() != 0) {
        return Malformed("InputEvent");
    }
    if (m.kind < kInputKeyVk || m.kind > kInputKeyScan || m.pressed > 1) return Malformed("InputEvent (out of range)");
    if (m.kind == kInputKeyScan && (m.code == 0 || m.code > (0xFFu | kScanExtended))) {
        return Malformed("InputEvent (scan code)");
    }
    return m;
}

namespace {

bool ValidIdText(std::string_view s) noexcept {
    if (s.empty() || s.size() > 64) return false;
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok) return false;
    }
    return true;
}

void WriteStrU16(Writer& w, std::string_view s) {
    const auto n = static_cast<std::uint16_t>(std::min<std::size_t>(s.size(), 65535));
    w.U16(n);
    w.Bytes(std::span(reinterpret_cast<const std::uint8_t*>(s.data()), n));
}

bool ReadStrU16(Reader& r, std::string& out, std::size_t maxLen) {
    std::uint16_t len = 0;
    if (!r.U16(len) || len > maxLen || r.Remaining() < len) return false;
    const auto span = r.Rest().subspan(0, len);
    std::uint8_t dummy = 0;
    for (std::size_t i = 0; i < len; ++i) {
        if (!r.U8(dummy)) return false;
    }
    out.assign(span.begin(), span.end());
    return true;
}

}  // namespace

std::vector<std::uint8_t> Encode(const GameCatalogMsg& m) {
    Writer w;
    const auto count = static_cast<std::uint16_t>(std::min<std::size_t>(m.games.size(), 64));
    w.U16(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& g = m.games[i];
        WriteStrU16(w, g.id);
        WriteStrU16(w, g.title);
        const auto artLen = static_cast<std::uint32_t>(std::min<std::size_t>(g.artworkPng.size(), 64 * 1024));
        w.U32(artLen);
        w.Bytes(std::span(g.artworkPng).subspan(0, artLen));
    }
    return w.Take();
}

Result<GameCatalogMsg> DecodeGameCatalog(std::span<const std::uint8_t> p) {
    Reader r(p);
    GameCatalogMsg m;
    std::uint16_t count = 0;
    if (!r.U16(count) || count > 64) return Malformed("GameCatalog");
    m.games.reserve(count);
    for (std::uint16_t i = 0; i < count; ++i) {
        GameCatalogEntryMsg e;
        std::uint32_t artLen = 0;
        if (!ReadStrU16(r, e.id, 64) || !ValidIdText(e.id) || !ReadStrU16(r, e.title, 128) || e.title.empty() ||
            !r.U32(artLen) || artLen > 64 * 1024 || r.Remaining() < artLen) {
            return Malformed("GameCatalog entry");
        }
        const auto artSpan = r.Rest().subspan(0, artLen);
        e.artworkPng.assign(artSpan.begin(), artSpan.end());
        std::uint8_t b = 0;
        for (std::uint32_t j = 0; j < artLen; ++j) {
            if (!r.U8(b)) return Malformed("GameCatalog artwork");
        }
        m.games.push_back(std::move(e));
    }
    if (r.Remaining() != 0) return Malformed("GameCatalog");
    return m;
}

std::vector<std::uint8_t> Encode(const LaunchGameRequestMsg& m) {
    Writer w;
    WriteStrU16(w, m.gameId);
    return w.Take();
}

Result<LaunchGameRequestMsg> DecodeLaunchGameRequest(std::span<const std::uint8_t> p) {
    Reader r(p);
    LaunchGameRequestMsg m;
    if (!ReadStrU16(r, m.gameId, 64) || !ValidIdText(m.gameId) || r.Remaining() != 0) {
        return Malformed("LaunchGameRequest");
    }
    return m;
}

std::vector<std::uint8_t> Encode(const SessionStatusMsg& m) {
    Writer w;
    w.U8(static_cast<std::uint8_t>(m.state));
    WriteStrU16(w, m.gameId);
    WriteStrU16(w, m.detail.size() > 512 ? m.detail.substr(0, 512) : m.detail);
    w.U8(static_cast<std::uint8_t>(m.error));
    return w.Take();
}

Result<SessionStatusMsg> DecodeSessionStatus(std::span<const std::uint8_t> p) {
    Reader r(p);
    SessionStatusMsg m;
    std::uint8_t st = 0, err = 0;
    if (!r.U8(st) || st > static_cast<std::uint8_t>(GameSessionState::ReturningToLibrary) ||
        !ReadStrU16(r, m.gameId, 64) || !ReadStrU16(r, m.detail, 512) || !r.U8(err) || err > kMaxSessionError ||
        r.Remaining() != 0) {
        return Malformed("SessionStatus");
    }
    if (!m.gameId.empty() && !ValidIdText(m.gameId)) return Malformed("SessionStatus (gameId)");
    m.state = static_cast<GameSessionState>(st);
    m.error = static_cast<SessionError>(err);
    return m;
}

std::vector<std::uint8_t> Encode(const AudioConfigMsg& m) {
    Writer w;
    w.U8(m.codec);
    w.U32(m.sampleRate);
    w.U16(m.channels);
    w.U16(m.frameMs);
    return w.Take();
}

Result<AudioConfigMsg> DecodeAudioConfig(std::span<const std::uint8_t> p) {
    Reader r(p);
    AudioConfigMsg m;
    if (!r.U8(m.codec) || !r.U32(m.sampleRate) || !r.U16(m.channels) || !r.U16(m.frameMs) || r.Remaining() != 0) {
        return Malformed("AudioConfig");
    }
    if (m.codec != 1 || m.sampleRate != 48000 || m.channels != 2 || m.frameMs != 20) {
        return Malformed("AudioConfig (unsupported format)");
    }
    return m;
}

std::array<std::uint8_t, AudioFrameHeaderMsg::kSize> Encode(const AudioFrameHeaderMsg& m) {
    std::array<std::uint8_t, AudioFrameHeaderMsg::kSize> b{};
    std::memcpy(&b[0], &m.sequence, 4);
    std::memcpy(&b[4], &m.timestampUs, 8);
    return b;
}

Result<AudioFrameHeaderMsg> DecodeAudioFrameHeader(std::span<const std::uint8_t> p) {
    Reader r(p);
    AudioFrameHeaderMsg m;
    if (!r.U32(m.sequence) || !r.I64(m.timestampUs) || r.Remaining() == 0) return Malformed("AudioFrame");
    return m;
}

std::vector<std::uint8_t> Encode(const InputStatusMsg& m) {
    Writer w;
    w.U8(m.enabled ? 1 : 0);
    WriteStrU16(w, m.reason);
    return w.Take();
}

Result<InputStatusMsg> DecodeInputStatus(std::span<const std::uint8_t> p) {
    Reader r(p);
    InputStatusMsg m;
    std::uint8_t en = 0;
    if (!r.U8(en) || en > 1 || !ReadStrU16(r, m.reason, 256) || r.Remaining() != 0) return Malformed("InputStatus");
    m.enabled = (en == 1);
    return m;
}

std::vector<std::uint8_t> Encode(const GamepadStateMsg& m) {
    Writer w;
    w.U16(m.buttons);
    w.U8(m.leftTrigger);
    w.U8(m.rightTrigger);
    w.I32(m.thumbLX);
    w.I32(m.thumbLY);
    w.I32(m.thumbRX);
    w.I32(m.thumbRY);
    return w.Take();
}

Result<GamepadStateMsg> DecodeGamepadState(std::span<const std::uint8_t> p) {
    Reader r(p);
    GamepadStateMsg m;
    std::int32_t lx = 0, ly = 0, rx = 0, ry = 0;
    if (!r.U16(m.buttons) || !r.U8(m.leftTrigger) || !r.U8(m.rightTrigger) || !r.I32(lx) || !r.I32(ly) ||
        !r.I32(rx) || !r.I32(ry) || r.Remaining() != 0) {
        return Malformed("GamepadState");
    }
    if (lx < -32768 || lx > 32767 || ly < -32768 || ly > 32767 || rx < -32768 || rx > 32767 || ry < -32768 || ry > 32767) {
        return Malformed("GamepadState (axis out of range)");
    }
    m.thumbLX = static_cast<std::int16_t>(lx);
    m.thumbLY = static_cast<std::int16_t>(ly);
    m.thumbRX = static_cast<std::int16_t>(rx);
    m.thumbRY = static_cast<std::int16_t>(ry);
    return m;
}

}  // namespace orbit::net

namespace orbit::net {

std::vector<std::uint8_t> Encode(const DeviceGrantMsg& m) {
    Writer w;
    w.Bytes(m.deviceId);
    w.Bytes(m.secret);
    w.I64(m.expiresUnix);
    return w.Take();
}

Result<DeviceGrantMsg> DecodeDeviceGrant(std::span<const std::uint8_t> p) {
    Reader r(p);
    DeviceGrantMsg m;
    if (!r.Bytes(m.deviceId) || !r.Bytes(m.secret) || !r.I64(m.expiresUnix) || r.Remaining() != 0) {
        return Malformed("DeviceGrant");
    }
    std::uint8_t acc = 0;
    for (auto b : m.deviceId) acc |= b;
    if (acc == 0 || m.expiresUnix <= 0) return Malformed("DeviceGrant");
    return m;
}


// ---- R4 / R4.3 ---------------------------------------------------------------------
std::vector<std::uint8_t> Encode(const ClientPreferencesMsg& m) {
    Writer w;
    w.U16(m.maxWidth);
    w.U16(m.maxHeight);
    w.U16(m.maxFps);
    w.U32(m.maxBitrateKbps);
    w.U8(m.softwareDecode);
    if (m.requestedWidth || m.requestedHeight || m.requestedFps || m.requestedBitrateKbps || m.preferredCodec || m.flags) {
        w.U16(m.requestedWidth);
        w.U16(m.requestedHeight);
        w.U16(m.requestedFps);
        w.U32(m.requestedBitrateKbps);
        w.U8(m.preferredCodec);
        w.U8(m.flags);
    }
    return w.Take();
}

std::vector<std::uint8_t> Encode(const CodecCapsMsg& m) {
    Writer w;
    w.U8(m.mask);
    w.U8(m.preference);
    return w.Take();
}

Result<CodecCapsMsg> DecodeCodecCaps(std::span<const std::uint8_t> p) {
    Reader r(p);
    CodecCapsMsg m;
    if (!r.U8(m.mask) || !r.U8(m.preference) || r.Remaining() != 0 || m.mask > 7 || m.preference > 3) return Malformed("CodecCaps");
    return m;
}

Result<ClientPreferencesMsg> DecodeClientPreferences(std::span<const std::uint8_t> p) {
    Reader r(p);
    ClientPreferencesMsg m;
    if (!r.U16(m.maxWidth) || !r.U16(m.maxHeight) || !r.U16(m.maxFps) || !r.U32(m.maxBitrateKbps) ||
        !r.U8(m.softwareDecode)) {
        return Malformed("ClientPreferences");
    }
    if (r.Remaining() != 0) {
        if (!r.U16(m.requestedWidth) || !r.U16(m.requestedHeight) || !r.U16(m.requestedFps) ||
            !r.U32(m.requestedBitrateKbps) || !r.U8(m.preferredCodec) || !r.U8(m.flags) || r.Remaining() != 0) {
            return Malformed("ClientPreferences (extension)");
        }
        if (m.requestedWidth > 7680 || m.requestedHeight > 4320 || m.requestedFps > 240 ||
            m.requestedBitrateKbps > 500000 || m.preferredCodec > 3 ||
            (m.requestedWidth != 0 && m.requestedWidth < 320) || (m.requestedHeight != 0 && m.requestedHeight < 180) ||
            (m.requestedFps != 0 && m.requestedFps < 10) || (m.requestedBitrateKbps != 0 && m.requestedBitrateKbps < 500)) {
            return Malformed("ClientPreferences (extension out of range)");
        }
    }
    if (m.maxWidth > 7680 || m.maxHeight > 4320 || m.maxFps > 240 || m.maxBitrateKbps > 500000 || m.softwareDecode > 1 ||
        (m.maxWidth != 0 && m.maxWidth < 320) || (m.maxHeight != 0 && m.maxHeight < 180) || (m.maxFps != 0 && m.maxFps < 10) ||
        (m.maxBitrateKbps != 0 && m.maxBitrateKbps < 500)) {
        return Malformed("ClientPreferences (out of range)");
    }
    return m;
}

std::string_view ToString(InputState s) noexcept {
    switch (s) {
        case InputState::Disabled: return "disabled";
        case InputState::WaitingForGame: return "waiting-for-game";
        case InputState::Active: return "active";
        case InputState::WaitingForFocus: return "waiting-for-focus";
        case InputState::ClientForeground: return "client-foreground";
        case InputState::BlockedByWindows: return "blocked-by-windows";
        case InputState::EmergencyStop: return "emergency-stop";
        case InputState::SecureDesktop: return "secure-desktop";
        case InputState::LockedByHost: return "locked-by-host";
        case InputState::SuspendedLocalActivity: return "suspended-local-activity";
    }
    return "unknown";
}

std::vector<std::uint8_t> Encode(const InputDiagnosticsMsg& m) {
    Writer w;
    w.U8(static_cast<std::uint8_t>(m.state));
    for (std::uint32_t v : {m.received, m.accepted, m.injected, m.injectFailures, m.rejectedDisabled, m.rejectedFocus,
                            m.rejectedShortcut, m.rejectedRate, m.rejectedInvalid, m.targetPid}) {
        w.U32(v);
    }
    w.U8(m.targetElevated);
    WriteStrU16(w, m.targetExe);
    if (m.generation || m.rejectedLocked || m.rejectedLocalPriority) {
        w.U32(m.rejectedLocked);
        w.U32(m.rejectedLocalPriority);
        if (m.generation) w.U64(m.generation);
    }
    return w.Take();
}

Result<InputDiagnosticsMsg> DecodeInputDiagnostics(std::span<const std::uint8_t> p) {
    Reader r(p);
    InputDiagnosticsMsg m;
    std::uint8_t state = 0;
    if (!r.U8(state) || state > static_cast<std::uint8_t>(InputState::SuspendedLocalActivity)) return Malformed("InputDiagnostics");
    m.state = static_cast<InputState>(state);
    for (std::uint32_t* v : {&m.received, &m.accepted, &m.injected, &m.injectFailures, &m.rejectedDisabled, &m.rejectedFocus,
                             &m.rejectedShortcut, &m.rejectedRate, &m.rejectedInvalid, &m.targetPid}) {
        if (!r.U32(*v)) return Malformed("InputDiagnostics");
    }
    if (!r.U8(m.targetElevated) || m.targetElevated > 1 || !ReadStrU16(r, m.targetExe, 260)) {
        return Malformed("InputDiagnostics");
    }
    if (r.Remaining() != 0) {
        if (!r.U32(m.rejectedLocked) || !r.U32(m.rejectedLocalPriority) ||
            (r.Remaining() && !r.U64(m.generation)) || r.Remaining() != 0) {
            return Malformed("InputDiagnostics (extension)");
        }
    }
    return m;
}

}  // namespace orbit::net

namespace orbit::net {

std::vector<std::uint8_t> Encode(const UdpOfferMsg& m) {
    Writer w;
    w.U8(m.version);
    w.U32(m.sessionId);
    w.U16(m.port);
    w.Bytes(m.key);
    w.U8(m.flags);
    return w.Take();
}

Result<UdpOfferMsg> DecodeUdpOffer(std::span<const std::uint8_t> p) {
    Reader r(p);
    UdpOfferMsg m;
    if (!r.U8(m.version) || !r.U32(m.sessionId) || !r.U16(m.port) || !r.Bytes(m.key) || !r.U8(m.flags) || r.Remaining() != 0) {
        return Malformed("UdpOffer");
    }
    if (m.version != UdpOfferMsg::kVersion || m.port == 0 || m.sessionId == 0) return Malformed("UdpOffer (values)");
    return m;
}

std::vector<std::uint8_t> Encode(const UdpStatusMsg& m) {
    Writer w;
    w.U8(static_cast<std::uint8_t>(m.code));
    w.U8(static_cast<std::uint8_t>(m.reason));
    return w.Take();
}

Result<UdpStatusMsg> DecodeUdpStatus(std::span<const std::uint8_t> p) {
    Reader r(p);
    std::uint8_t code = 0, reason = 0;
    if (!r.U8(code) || !r.U8(reason) || r.Remaining() != 0) return Malformed("UdpStatus");
    if (code < 1 || code > 2 || reason > 6) return Malformed("UdpStatus (values)");
    return UdpStatusMsg{static_cast<UdpStatusCode>(code), static_cast<UdpFallbackReason>(reason)};
}

std::string_view ToString(UdpFallbackReason r) noexcept {
    switch (r) {
        case UdpFallbackReason::None: return "none";
        case UdpFallbackReason::ProbeTimeout: return "probe-timeout";
        case UdpFallbackReason::ClientRxTimeout: return "client-rx-timeout";
        case UdpFallbackReason::HostRxTimeout: return "host-rx-timeout";
        case UdpFallbackReason::DisabledByUser: return "disabled-by-user";
        case UdpFallbackReason::SocketError: return "socket-error";
        case UdpFallbackReason::VideoStalled: return "video-stalled";
    }
    return "unknown";
}

UdpFallbackReason ForPeer(UdpFallbackReason r, bool peerV2, UdpFallbackReason legacy) noexcept {
    return (!peerV2 && static_cast<std::uint8_t>(r) > 5) ? legacy : r;
}

std::string_view ToString(UdpTransportState s) noexcept {
    switch (s) {
        case UdpTransportState::TcpOnly: return "TCP-TLS";
        case UdpTransportState::Probing: return "TCP-TLS (probing UDP)";
        case UdpTransportState::UdpActive: return "UDP-GCM";
        case UdpTransportState::TcpFallback: return "TCP-TLS (fallback)";
    }
    return "TCP-TLS";
}

}  // namespace orbit::net

namespace orbit::net {

std::vector<std::uint8_t> Encode(const GamepadStateV2Msg& m) {
    Writer w;
    w.U8(kGamepadStateVersion);
    w.U8(m.slot);
    w.U8(m.connected ? kGamepadFlagConnected : 0);
    w.U16(m.buttons);
    w.U8(m.leftTrigger);
    w.U8(m.rightTrigger);
    w.I16(m.thumbLX);
    w.I16(m.thumbLY);
    w.I16(m.thumbRX);
    w.I16(m.thumbRY);
    w.U32(m.seq);
    return w.Take();
}

Result<GamepadStateV2Msg> DecodeGamepadStateAny(std::span<const std::uint8_t> p) {
    if (p.size() == kGamepadStateLegacySize) {  // R2 payload: one controller, no slot / sequence
        auto legacy = DecodeGamepadState(p);
        if (!legacy) return std::unexpected(legacy.error());
        GamepadStateV2Msg m;
        m.slot = 0;
        m.connected = true;
        m.buttons = static_cast<std::uint16_t>(legacy->buttons & kGamepadValidButtons);
        m.leftTrigger = legacy->leftTrigger;
        m.rightTrigger = legacy->rightTrigger;
        m.thumbLX = legacy->thumbLX;
        m.thumbLY = legacy->thumbLY;
        m.thumbRX = legacy->thumbRX;
        m.thumbRY = legacy->thumbRY;
        return m;
    }
    if (p.size() != kGamepadStateV2Size) return Malformed("GamepadState (size)");
    Reader r(p);
    GamepadStateV2Msg m;
    std::uint8_t version = 0, flags = 0;
    if (!r.U8(version) || !r.U8(m.slot) || !r.U8(flags) || !r.U16(m.buttons) || !r.U8(m.leftTrigger) ||
        !r.U8(m.rightTrigger) || !r.I16(m.thumbLX) || !r.I16(m.thumbLY) || !r.I16(m.thumbRX) || !r.I16(m.thumbRY) ||
        !r.U32(m.seq) || r.Remaining() != 0) {
        return Malformed("GamepadState");
    }
    if (version != kGamepadStateVersion) return Malformed("GamepadState (version)");
    if (m.slot >= kMaxGamepadSlots) return Malformed("GamepadState (slot)");
    if ((flags & ~kGamepadFlagConnected) != 0) return Malformed("GamepadState (flags)");
    m.connected = (flags & kGamepadFlagConnected) != 0;
    m.buttons = static_cast<std::uint16_t>(m.buttons & kGamepadValidButtons);  // sanitize: unused XInput bits
    return m;
}

std::vector<std::uint8_t> Encode(const GamepadRumbleMsg& m) {
    Writer w;
    w.U8(m.slot);
    w.U8(m.largeMotor);
    w.U8(m.smallMotor);
    return w.Take();
}

Result<GamepadRumbleMsg> DecodeGamepadRumble(std::span<const std::uint8_t> p) {
    Reader r(p);
    GamepadRumbleMsg m;
    if (!r.U8(m.slot) || !r.U8(m.largeMotor) || !r.U8(m.smallMotor) || r.Remaining() != 0) return Malformed("GamepadRumble");
    if (m.slot >= kMaxGamepadSlots) return Malformed("GamepadRumble (slot)");
    return m;
}

std::vector<std::uint8_t> Encode(const GamepadHostStatusMsg& m) {
    Writer w;
    w.U8(static_cast<std::uint8_t>(m.backend));
    w.U8(m.connectedSlots);
    w.U32(m.received);
    w.U32(m.injected);
    w.U32(m.rejected);
    w.U8(m.reserved);
    return w.Take();
}

Result<GamepadHostStatusMsg> DecodeGamepadHostStatus(std::span<const std::uint8_t> p) {
    Reader r(p);
    GamepadHostStatusMsg m;
    std::uint8_t backend = 0;
    if (!r.U8(backend) || !r.U8(m.connectedSlots) || !r.U32(m.received) || !r.U32(m.injected) || !r.U32(m.rejected) ||
        !r.U8(m.reserved) || r.Remaining() != 0) {
        return Malformed("GamepadHostStatus");
    }
    if (backend > static_cast<std::uint8_t>(GamepadBackendState::Disabled) || (m.connectedSlots & 0xF0) != 0) {
        return Malformed("GamepadHostStatus (values)");
    }
    m.backend = static_cast<GamepadBackendState>(backend);
    return m;
}

std::string_view ToString(GamepadBackendState s) noexcept {
    switch (s) {
        case GamepadBackendState::Unavailable: return "unavailable";
        case GamepadBackendState::Ready: return "ready";
        case GamepadBackendState::Disabled: return "ready (input gated)";
    }
    return "?";
}

}  // namespace orbit::net
