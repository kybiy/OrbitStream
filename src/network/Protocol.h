#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/Result.h"

namespace orbit::net {

// Wire format v1 (all integers little-endian). See docs/PROTOCOL.md.
//
//   Header (16 bytes): magic u32 "ORBS" | version u8 | type u8 | flags u16 |
//                      payloadLength u32 | sequence u32
//
// `sequence` starts at 0 for each direction of each connection and must
// increase by exactly one per message; anything else is a protocol error.
inline constexpr std::uint32_t kMagic = 0x5342524F;  // bytes 'O' 'R' 'B' 'S'
// v2 (R3): SessionStatus carries a SessionError, InputEvent kind 5 (scan-code keys),
// device pairing messages. v1 peers are refused with an explicit "update both" error.
inline constexpr std::uint8_t kProtocolVersion = 2;
inline constexpr std::size_t kHeaderSize = 16;
inline constexpr std::uint32_t kMaxControlPayload = 4 * 1024;
inline constexpr std::uint32_t kMaxCatalogPayload = 2 * 1024 * 1024;
inline constexpr std::uint32_t kMaxAudioPayload = 16 * 1024;
inline constexpr std::uint32_t kMaxVideoPayload = 8 * 1024 * 1024;

enum class MessageType : std::uint8_t {
    Hello = 1,             // C->H
    Challenge = 2,         // H->C
    AuthResponse = 3,      // C->H
    AuthResult = 4,        // H->C
    StreamConfig = 5,      // H->C
    VideoFrame = 6,        // H->C
    KeyframeRequest = 7,   // C->H
    Ping = 8,              // both
    Pong = 9,              // both
    ClientStats = 10,      // C->H
    Disconnect = 11,       // both
    InputEvent = 12,       // C->H
    GameCatalog = 13,      // H->C (authorised game list only, no paths/args)
    LaunchGameRequest = 14,// C->H
    StopGameRequest = 15,  // C->H
    SessionStatus = 16,    // H->C
    AudioConfig = 17,      // H->C
    AudioFrame = 18,       // H->C
    InputStatus = 19,      // H->C
    GamepadState = 20,     // C->H
    DeviceGrant = 21,      // H->C, TLS only: per-device credential after first pairing (v2)
    ClientPreferences = 22,// C->H (R4): client profile limits; the host may only LOWER its own settings
    InputDiagnostics = 23, // H->C (R4): why remote input is or is not delivered (no keystroke contents)
    // R5.3 (TLS only, sent only to peers that advertised kPrefFlagUdpMedia / received an offer). IDs 24..63
    // stay unknown on purpose: older peers keep rejecting them exactly as before.
    UdpOffer = 64,         // H->C: per-session UDP media key, sessionId and port (never logged)
    UdpStatus = 65,        // both: UDP probe succeeded (activate) / fall back to TCP media
    // R6.0 (H->C, sent only to clients that advertised kPrefFlagGamepad: older clients never see them).
    GamepadRumble = 66,      // H->C: force feedback for one virtual controller slot
    GamepadHostStatus = 67,  // H->C: virtual controller backend state + per-session counters (diagnostics)
    CodecCaps = 68,          // both (R7.0): H->C NVENC encode mask (flagged clients only), C->H HW decode mask + preference
};

// StopGameRequest 1-byte payload modes (backward-compatible with R2/R3/R4 0-byte or 0x00 payloads).
inline constexpr std::uint8_t kStopGameReturnToLibrary = 0;
inline constexpr std::uint8_t kStopGameAndDisconnect = 1;  // R5.2: explicit authenticated close-game + disconnect

// Ids 69-72 belonged to the R9.0 Desktop mode (FeatureCaps, MonitorList, SwitchMonitor, ClipboardText), removed in R9.1, and
// input kind 6 to its absolute mouse. Never reuse them. An R9.0 peer that still sends one is not disconnected: the parser
// drops the message.
[[nodiscard]] constexpr bool IsRetiredType(std::uint8_t type) noexcept { return type >= 69 && type <= 72; }
[[nodiscard]] bool IsKnownType(std::uint8_t type) noexcept;
[[nodiscard]] std::uint32_t MaxPayloadFor(MessageType type) noexcept;

struct MessageHeader {
    MessageType type{};
    std::uint16_t flags = 0;
    std::uint32_t payloadLength = 0;
    std::uint32_t sequence = 0;
};

struct Message {
    MessageHeader header;
    std::vector<std::uint8_t> payload;
};

[[nodiscard]] std::array<std::uint8_t, kHeaderSize> EncodeHeader(const MessageHeader& h);
[[nodiscard]] Result<MessageHeader> DecodeHeader(std::span<const std::uint8_t> bytes, std::uint32_t expectedSequence);

// Incremental, bounded stream parser: Feed() arbitrary chunks, then call
// Next() until it returns nullopt. Any error is fatal for the connection.
class MessageParser {
public:
    [[nodiscard]] Status Feed(std::span<const std::uint8_t> bytes);
    [[nodiscard]] Result<std::optional<Message>> Next();
    [[nodiscard]] std::size_t Buffered() const noexcept { return buffer_.size() - offset_; }

private:
    std::vector<std::uint8_t> buffer_;
    std::size_t offset_ = 0;
    std::uint32_t expectedSequence_ = 0;
    std::optional<MessageHeader> pending_;
    bool failed_ = false;
};

// ---- payloads -------------------------------------------------------------

using Nonce = std::array<std::uint8_t, 32>;

enum class AuthStatus : std::uint8_t {
    Ok = 0, Denied = 1, LockedOut = 2, ConsentRefused = 3, Busy = 4, VersionMismatch = 5,
    PairingCodeExpired = 6,  // v2: the host's pairing code expired; create a new one on the host
    DeviceNotPaired = 7,     // v2: device credential unknown, revoked or expired
};
// Error::native value carried by a client-side handshake failure that came from an AuthResult, so the
// client can classify it without matching message text.
inline constexpr long kAuthNativeBase = 0x4F410000;
[[nodiscard]] constexpr long AuthNative(AuthStatus s) noexcept { return kAuthNativeBase + static_cast<long>(s); }
[[nodiscard]] constexpr bool IsAuthNative(long native) noexcept { return native >= kAuthNativeBase && native < kAuthNativeBase + 256; }
enum class DisconnectReason : std::uint8_t { Normal = 0, Timeout = 1, ProtocolError = 2, HostStopped = 3, KickedByHost = 4, ClientClosed = 5 };
enum class KeyframeReason : std::uint8_t { Join = 0, DecoderError = 1, FramesDropped = 2 };
enum class GameSessionState : std::uint8_t {
    Disconnected = 0,
    Authenticating = 1,
    GameSelection = 2,
    LaunchingGame = 3,
    WaitingForGameWindow = 4,
    Playing = 5,
    Paused = 6,
    GameClosed = 7,
    ReturningToLibrary = 8,
};
[[nodiscard]] std::string_view ToString(GameSessionState s) noexcept;

// Why a game session did not start or ended (carried in SessionStatus so the client can explain it).
enum class SessionError : std::uint8_t {
    None = 0,
    LaunchFailed = 1,        // executable / Steam could not be started
    WindowTimeout = 2,       // no stable capturable window within the launch timeout
    CaptureFailed = 3,       // Windows.Graphics.Capture / encoder could not start on the window
    GameExited = 4,          // game process tree ended normally
    GameCrashed = 5,         // game ended with an exception / failure exit code
    AudioUnavailable = 6,    // informational: video continues without game audio
    NotAuthorized = 7,       // game not in the host library / remote access disabled
    StoppedByUser = 8,       // client pressed Return to Library or host stopped the game
    HostError = 9,           // unexpected host-side failure
    WaitingForElevation = 10, // game requested Windows administrator approval (UAC)
    ElevationRefused = 11,    // administrator authorization was cancelled or denied
    ElevatedGameUipi = 12,    // game is running elevated; remote input restricted by Windows UIPI
    CloseRejectedByHostPolicy = 13,  // R5.2: host remote-input lock or policy rejected CloseGameAndDisconnectRequest
};
inline constexpr std::uint8_t kMaxSessionError = 13;
[[nodiscard]] std::string_view ToString(SessionError e) noexcept;

// InputEvent kinds.
inline constexpr std::uint8_t kInputKeyVk = 1;        // code = virtual-key (R2 compatible)
inline constexpr std::uint8_t kInputMouseMove = 2;    // x,y = relative delta
inline constexpr std::uint8_t kInputMouseButton = 3;  // code = 1 left, 2 right, 3 middle, 4/5 X buttons
inline constexpr std::uint8_t kInputWheel = 4;        // y = wheel delta, x = horizontal delta
inline constexpr std::uint8_t kInputKeyScan = 5;      // code = scan code | kScanExtended; layout independent
inline constexpr std::uint32_t kScanExtended = 0x100;

struct HelloMsg {
    std::uint16_t protocolVersion = kProtocolVersion;
    Nonce clientNonce{};
    std::string clientName;  // 1..64 bytes, printable ASCII
    std::array<std::uint8_t, 16> deviceId{};  // v2: all zero = pair with the session code
};
struct DeviceGrantMsg {
    std::array<std::uint8_t, 16> deviceId{};
    std::array<std::uint8_t, 32> secret{};  // never logged; stored DPAPI-encrypted by the client
    std::int64_t expiresUnix = 0;
};
struct ChallengeMsg {
    Nonce hostNonce{};
};
struct AuthResponseMsg {
    std::array<std::uint8_t, 32> proof{};
};
struct AuthResultMsg {
    AuthStatus status = AuthStatus::Denied;
    std::array<std::uint8_t, 32> hostProof{};  // zero unless status == Ok
};
inline constexpr std::uint8_t kStreamFlagHostDisplayMatched = 1u << 0;
inline constexpr std::uint8_t kStreamFlagAdaptiveBitrateActive = 1u << 1;

struct StreamConfigMsg {
    std::uint8_t codec = 1;  // VideoCodec
    std::uint16_t width = 0, height = 0, fps = 0;
    std::uint32_t bitrateKbps = 0;
    std::uint16_t sourceWidth = 0, sourceHeight = 0;
    // R4.3 optional extension (zero when talking to R4.2 peers):
    std::uint16_t hostDisplayWidth = 0, hostDisplayHeight = 0, hostDisplayRefreshHz = 0;
    std::uint32_t targetBitrateKbps = 0, currentBitrateKbps = 0;
    std::uint8_t flags = 0;
};
struct VideoFrameHeaderMsg {
    static constexpr std::size_t kSize = 25;
    std::uint64_t frameNumber = 0;
    std::int64_t captureUs = 0;  // host clock
    std::int64_t sendUs = 0;     // host clock
    bool keyframe = false;
};
struct PingMsg {
    std::uint32_t id = 0;
    std::int64_t sendUs = 0;  // sender's clock, echoed back verbatim
};
struct ClientStatsMsg {
    std::uint32_t receivedFpsX100 = 0, decodedFpsX100 = 0, renderedFpsX100 = 0;
    std::uint32_t droppedFrames = 0;
    std::uint32_t decodeUsAvg = 0;
    std::uint32_t rttUs = 0;
};
struct InputEventMsg {
    std::uint8_t kind = 0;  // 1 key, 2 mouse move, 3 mouse button, 4 wheel
    std::uint32_t code = 0;
    std::int32_t x = 0, y = 0;
    std::uint8_t pressed = 0;
    std::uint64_t generation = 0;
};
struct GameCatalogEntryMsg {
    std::string id;
    std::string title;
    std::vector<std::uint8_t> artworkPng;  // <= 64 KiB
};
struct GameCatalogMsg {
    std::vector<GameCatalogEntryMsg> games;
};
struct LaunchGameRequestMsg {
    std::string gameId;
};
struct SessionStatusMsg {
    GameSessionState state = GameSessionState::Disconnected;
    std::string gameId;
    std::string detail;
    SessionError error = SessionError::None;
};
struct AudioConfigMsg {
    std::uint8_t codec = 1;  // 1 = Opus
    std::uint32_t sampleRate = 48000;
    std::uint16_t channels = 2;
    std::uint16_t frameMs = 20;
};
struct AudioFrameHeaderMsg {
    static constexpr std::size_t kSize = 12;
    std::uint32_t sequence = 0;
    std::int64_t timestampUs = 0;
};
struct InputStatusMsg {
    bool enabled = false;
    std::string reason;
};
struct GamepadStateMsg {
    std::uint16_t buttons = 0;
    std::uint8_t leftTrigger = 0, rightTrigger = 0;
    std::int16_t thumbLX = 0, thumbLY = 0, thumbRX = 0, thumbRY = 0;
};

[[nodiscard]] std::vector<std::uint8_t> Encode(const HelloMsg& m);
[[nodiscard]] std::vector<std::uint8_t> Encode(const ChallengeMsg& m);
[[nodiscard]] std::vector<std::uint8_t> Encode(const AuthResponseMsg& m);
[[nodiscard]] std::vector<std::uint8_t> Encode(const AuthResultMsg& m);
[[nodiscard]] std::vector<std::uint8_t> Encode(const StreamConfigMsg& m);
[[nodiscard]] std::array<std::uint8_t, VideoFrameHeaderMsg::kSize> Encode(const VideoFrameHeaderMsg& m);
[[nodiscard]] std::vector<std::uint8_t> Encode(const PingMsg& m);
[[nodiscard]] std::vector<std::uint8_t> Encode(const ClientStatsMsg& m);
[[nodiscard]] std::vector<std::uint8_t> EncodeU8(std::uint8_t value);
[[nodiscard]] std::vector<std::uint8_t> Encode(const InputEventMsg& m);
[[nodiscard]] std::vector<std::uint8_t> Encode(const GameCatalogMsg& m);
[[nodiscard]] std::vector<std::uint8_t> Encode(const LaunchGameRequestMsg& m);
[[nodiscard]] std::vector<std::uint8_t> Encode(const SessionStatusMsg& m);
[[nodiscard]] std::vector<std::uint8_t> Encode(const AudioConfigMsg& m);
[[nodiscard]] std::array<std::uint8_t, AudioFrameHeaderMsg::kSize> Encode(const AudioFrameHeaderMsg& m);
[[nodiscard]] std::vector<std::uint8_t> Encode(const InputStatusMsg& m);
[[nodiscard]] std::vector<std::uint8_t> Encode(const GamepadStateMsg& m);

[[nodiscard]] Result<HelloMsg> DecodeHello(std::span<const std::uint8_t> p);
[[nodiscard]] std::vector<std::uint8_t> Encode(const DeviceGrantMsg& m);
[[nodiscard]] Result<DeviceGrantMsg> DecodeDeviceGrant(std::span<const std::uint8_t> p);
[[nodiscard]] Result<ChallengeMsg> DecodeChallenge(std::span<const std::uint8_t> p);
[[nodiscard]] Result<AuthResponseMsg> DecodeAuthResponse(std::span<const std::uint8_t> p);
[[nodiscard]] Result<AuthResultMsg> DecodeAuthResult(std::span<const std::uint8_t> p);
[[nodiscard]] Result<StreamConfigMsg> DecodeStreamConfig(std::span<const std::uint8_t> p);
// Returns the header; the bitstream is p.subspan(VideoFrameHeaderMsg::kSize).
[[nodiscard]] Result<VideoFrameHeaderMsg> DecodeVideoFrameHeader(std::span<const std::uint8_t> p);
[[nodiscard]] Result<PingMsg> DecodePing(std::span<const std::uint8_t> p);
[[nodiscard]] Result<ClientStatsMsg> DecodeClientStats(std::span<const std::uint8_t> p);
[[nodiscard]] Result<std::uint8_t> DecodeU8(std::span<const std::uint8_t> p, std::uint8_t maxValue);
[[nodiscard]] Result<InputEventMsg> DecodeInputEvent(std::span<const std::uint8_t> p);
[[nodiscard]] Result<GameCatalogMsg> DecodeGameCatalog(std::span<const std::uint8_t> p);
[[nodiscard]] Result<LaunchGameRequestMsg> DecodeLaunchGameRequest(std::span<const std::uint8_t> p);
[[nodiscard]] Result<SessionStatusMsg> DecodeSessionStatus(std::span<const std::uint8_t> p);
[[nodiscard]] Result<AudioConfigMsg> DecodeAudioConfig(std::span<const std::uint8_t> p);
[[nodiscard]] Result<AudioFrameHeaderMsg> DecodeAudioFrameHeader(std::span<const std::uint8_t> p);
[[nodiscard]] Result<InputStatusMsg> DecodeInputStatus(std::span<const std::uint8_t> p);
[[nodiscard]] Result<GamepadStateMsg> DecodeGamepadState(std::span<const std::uint8_t> p);

// ---- R4 / R4.3 additions ------------------------------------------------------------
inline constexpr std::uint8_t kPrefFlagMatchHostDisplay = 1u << 0;
inline constexpr std::uint8_t kPrefFlagAdaptiveBitrate = 1u << 1;
inline constexpr std::uint8_t kPrefFlagLowLatencyPacing = 1u << 2;
inline constexpr std::uint8_t kPrefFlagUseClientNative = 1u << 3;
inline constexpr std::uint8_t kPrefFlagUdpMedia = 1u << 4;  // R5.3: client can receive encrypted UDP media
// R5.4: client understands the R5.4 UDP extensions (UdpFallbackReason >= 6, IDR on activation, and in
// Stage 2 FEC parity / NACK / loss feedback channels). Ignored by older hosts.
inline constexpr std::uint8_t kPrefFlagUdpV2 = 1u << 5;
// R6.0: client forwards XInput controllers (GamepadState v2) and accepts GamepadRumble / GamepadHostStatus.
inline constexpr std::uint8_t kPrefFlagGamepad = 1u << 6;
// R7.0: client negotiates the video codec (CodecCaps). preferredCodec stays H.264-safe for pre-R7.0 hosts.
inline constexpr std::uint8_t kPrefFlagCodecCaps = 1u << 7;

struct CodecCapsMsg {
    std::uint8_t mask = 0;        // kCodecMask* (H->C: NVENC encode; C->H: hardware decode)
    std::uint8_t preference = 0;  // C->H: CodecPreference (0 Auto, 1 H.264, 2 HEVC, 3 AV1); H->C: 0
};
[[nodiscard]] std::vector<std::uint8_t> Encode(const CodecCapsMsg& m);
[[nodiscard]] Result<CodecCapsMsg> DecodeCodecCaps(std::span<const std::uint8_t> p);

struct ClientPreferencesMsg {
    std::uint16_t maxWidth = 0, maxHeight = 0, maxFps = 0;  // 0 = no limit
    std::uint32_t maxBitrateKbps = 0;                       // 0 = no limit
    std::uint8_t softwareDecode = 0;                        // informational: client decodes on the CPU
    // R4.3 optional extension (backward-compatible):
    std::uint16_t requestedWidth = 0, requestedHeight = 0, requestedFps = 0;
    std::uint32_t requestedBitrateKbps = 0;
    std::uint8_t preferredCodec = 0;  // 0 = default (H.264), 1 = H264, 2 = HEVC, 3 = AV1
    std::uint8_t flags = 0;
};
[[nodiscard]] std::vector<std::uint8_t> Encode(const ClientPreferencesMsg& m);
[[nodiscard]] Result<ClientPreferencesMsg> DecodeClientPreferences(std::span<const std::uint8_t> p);

// Remote-input state as seen by the host. Never contains key codes or typed text.
enum class InputState : std::uint8_t {
    Disabled = 0,          // host user has not allowed remote input
    WaitingForGame = 1,    // no game running / no game window yet
    Active = 2,            // game window is foreground: input is delivered
    WaitingForFocus = 3,   // another host window is in the foreground
    ClientForeground = 4,  // the OrbitStream Client itself is foreground on the host (same-PC test)
    BlockedByWindows = 5,  // SendInput refused (UIPI: elevated game, or secure desktop)
    EmergencyStop = 6,     // local emergency stop latched
    SecureDesktop = 7,     // workstation locked / UAC / Ctrl+Alt+Del screen
    LockedByHost = 8,      // R4.3.2: Host owner temporarily locked remote input (video/audio continue)
    SuspendedLocalActivity = 9,  // R4.3.2: temporarily suspended due to local physical input priority
};
[[nodiscard]] std::string_view ToString(InputState s) noexcept;

struct InputDiagnosticsMsg {
    InputState state = InputState::Disabled;
    std::uint32_t received = 0, accepted = 0, injected = 0, injectFailures = 0;
    std::uint32_t rejectedDisabled = 0, rejectedFocus = 0, rejectedShortcut = 0, rejectedRate = 0, rejectedInvalid = 0;
    std::uint32_t targetPid = 0;
    std::uint8_t targetElevated = 0;  // game runs elevated while the host does not (UIPI)
    std::string targetExe;            // authorised game executable name only
    // R4.3.2 optional trailing counters (zero when talking to R4..R4.3.1 peers):
    std::uint32_t rejectedLocked = 0, rejectedLocalPriority = 0;
    std::uint64_t generation = 0;
};
[[nodiscard]] std::vector<std::uint8_t> Encode(const InputDiagnosticsMsg& m);
[[nodiscard]] Result<InputDiagnosticsMsg> DecodeInputDiagnostics(std::span<const std::uint8_t> p);

}  // namespace orbit::net

namespace orbit::net {

// ---- R5.3 encrypted UDP media negotiation (control plane stays on TLS) ----------------------------
struct UdpOfferMsg {
    static constexpr std::uint8_t kVersion = 1;
    std::uint8_t version = kVersion;
    std::uint32_t sessionId = 0;
    std::uint16_t port = 0;
    std::array<std::uint8_t, 32> key{};  // AES-256-GCM, ephemeral per session: never logged
    std::uint8_t flags = 0;  // kUdpOfferFlag*; R5.3 clients ignore unknown bits
};
inline constexpr std::uint8_t kUdpOfferFlagV2 = 1u << 0;  // R5.4 host: same extensions as kPrefFlagUdpV2
[[nodiscard]] std::vector<std::uint8_t> Encode(const UdpOfferMsg& m);
[[nodiscard]] Result<UdpOfferMsg> DecodeUdpOffer(std::span<const std::uint8_t> p);

enum class UdpStatusCode : std::uint8_t { Active = 1, Fallback = 2 };
enum class UdpFallbackReason : std::uint8_t {
    None = 0,
    ProbeTimeout = 1,     // UDP blocked / no authenticated reply within the probe window
    ClientRxTimeout = 2,  // client stopped receiving UDP at runtime
    HostRxTimeout = 3,    // host stopped receiving UDP at runtime
    DisabledByUser = 4,   // client toggle "prefer UDP" switched off
    SocketError = 5,
    VideoStalled = 6,     // R5.4: UDP alive (ping/audio) but no video frame reached the decoder
};
// R5.3 peers reject reasons > 5 as malformed: map R5.4-only reasons before sending to a legacy peer.
[[nodiscard]] UdpFallbackReason ForPeer(UdpFallbackReason r, bool peerV2, UdpFallbackReason legacy) noexcept;
struct UdpStatusMsg {
    UdpStatusCode code = UdpStatusCode::Fallback;
    UdpFallbackReason reason = UdpFallbackReason::None;
};
[[nodiscard]] std::vector<std::uint8_t> Encode(const UdpStatusMsg& m);
[[nodiscard]] Result<UdpStatusMsg> DecodeUdpStatus(std::span<const std::uint8_t> p);
[[nodiscard]] std::string_view ToString(UdpFallbackReason r) noexcept;

enum class UdpTransportState : std::uint8_t { TcpOnly = 0, Probing = 1, UdpActive = 2, TcpFallback = 3 };
// "TCP-TLS", "TCP-TLS (probing UDP)", "UDP-GCM", "TCP-TLS (fallback)"
[[nodiscard]] std::string_view ToString(UdpTransportState s) noexcept;

}  // namespace orbit::net

namespace orbit::net {

// ---- R6.0 virtual Xbox 360 controller ------------------------------------------------------------------
// GamepadState (type 20, C->H) payload v2: version(1) slot(1) flags(1) buttons(2) LT(1) RT(1) LX LY RX RY (4 x i16)
// seq(4) = 19 bytes. The R2 payload (20 bytes, no slot/seq) is still decoded as slot 0, connected. Hosts before
// R6.0 ignore type 20 without decoding it, so v2 is safe to send to them.
inline constexpr std::uint8_t kGamepadStateVersion = 1;
inline constexpr std::size_t kGamepadStateV2Size = 19;
inline constexpr std::size_t kGamepadStateLegacySize = 20;
inline constexpr std::uint8_t kMaxGamepadSlots = 4;
inline constexpr std::uint8_t kGamepadFlagConnected = 1u << 0;
// XInput button bits that exist (0x0400 and 0x0800 are unused by XInput): other bits are cleared on decode.
inline constexpr std::uint16_t kGamepadValidButtons = 0xF3FF;

struct GamepadStateV2Msg {
    std::uint8_t slot = 0;  // 0..3
    bool connected = false;
    std::uint16_t buttons = 0;  // XINPUT_GAMEPAD_* bitmask
    std::uint8_t leftTrigger = 0, rightTrigger = 0;
    std::int16_t thumbLX = 0, thumbLY = 0, thumbRX = 0, thumbRY = 0;
    std::uint32_t seq = 0;
    [[nodiscard]] bool IsNeutral() const noexcept {
        return buttons == 0 && leftTrigger == 0 && rightTrigger == 0 && thumbLX == 0 && thumbLY == 0 && thumbRX == 0 &&
               thumbRY == 0;
    }
    friend bool operator==(const GamepadStateV2Msg&, const GamepadStateV2Msg&) = default;
};
[[nodiscard]] std::vector<std::uint8_t> Encode(const GamepadStateV2Msg& m);
// Accepts the v2 payload and the legacy R2 payload; rejects any other size, version, slot >= 4 or flag bits.
[[nodiscard]] Result<GamepadStateV2Msg> DecodeGamepadStateAny(std::span<const std::uint8_t> p);

struct GamepadRumbleMsg {  // 3 bytes
    std::uint8_t slot = 0;
    std::uint8_t largeMotor = 0, smallMotor = 0;
    friend bool operator==(const GamepadRumbleMsg&, const GamepadRumbleMsg&) = default;
};
[[nodiscard]] std::vector<std::uint8_t> Encode(const GamepadRumbleMsg& m);
[[nodiscard]] Result<GamepadRumbleMsg> DecodeGamepadRumble(std::span<const std::uint8_t> p);

enum class GamepadBackendState : std::uint8_t {
    Unavailable = 0,  // ViGEmClient.dll or the ViGEmBus driver is not installed (keyboard/mouse unaffected)
    Ready = 1,
    Disabled = 2,     // remote input not authorised, locked, or the game window not focused
};
struct GamepadHostStatusMsg {  // 15 bytes
    GamepadBackendState backend = GamepadBackendState::Unavailable;
    std::uint8_t connectedSlots = 0;  // bitmask of plugged virtual controllers
    std::uint32_t received = 0, injected = 0, rejected = 0;
    std::uint8_t reserved = 0;
    friend bool operator==(const GamepadHostStatusMsg&, const GamepadHostStatusMsg&) = default;
};
[[nodiscard]] std::vector<std::uint8_t> Encode(const GamepadHostStatusMsg& m);
[[nodiscard]] Result<GamepadHostStatusMsg> DecodeGamepadHostStatus(std::span<const std::uint8_t> p);
[[nodiscard]] std::string_view ToString(GamepadBackendState s) noexcept;

}  // namespace orbit::net
