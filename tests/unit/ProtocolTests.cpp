#include <gtest/gtest.h>

#include <random>

#include "network/KeyframeGate.h"
#include "network/Protocol.h"

using namespace orbit;
using namespace orbit::net;

namespace {

std::vector<std::uint8_t> Frame(MessageType type, std::uint32_t seq, const std::vector<std::uint8_t>& payload) {
    MessageHeader h;
    h.type = type;
    h.sequence = seq;
    h.payloadLength = static_cast<std::uint32_t>(payload.size());
    auto hdr = EncodeHeader(h);
    std::vector<std::uint8_t> out(hdr.begin(), hdr.end());
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

}  // namespace

TEST(Protocol, HeaderRoundTrip) {
    MessageHeader h{MessageType::VideoFrame, 0, 1234, 7};
    const auto bytes = EncodeHeader(h);
    auto d = DecodeHeader(bytes, 7);
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(d->type, MessageType::VideoFrame);
    EXPECT_EQ(d->payloadLength, 1234u);
    EXPECT_EQ(d->sequence, 7u);
}

TEST(Protocol, RejectsBadMagicVersionTypeFlagsAndSize) {
    MessageHeader h{MessageType::Ping, 0, 12, 0};
    auto good = EncodeHeader(h);

    auto bad = good;
    bad[0] ^= 0xFF;
    EXPECT_EQ(DecodeHeader(bad, 0).error().code, ErrorCode::ProtocolError);

    bad = good;
    bad[4] = 99;  // version
    EXPECT_FALSE(DecodeHeader(bad, 0).has_value());

    bad = good;
    bad[5] = 200;  // unknown type
    EXPECT_FALSE(DecodeHeader(bad, 0).has_value());

    bad = good;
    bad[6] = 1;  // reserved flags
    EXPECT_FALSE(DecodeHeader(bad, 0).has_value());

    MessageHeader huge{MessageType::Ping, 0, kMaxControlPayload + 1, 0};
    EXPECT_FALSE(DecodeHeader(EncodeHeader(huge), 0).has_value());  // control messages are small
    MessageHeader hugeVideo{MessageType::VideoFrame, 0, kMaxVideoPayload + 1, 0};
    EXPECT_FALSE(DecodeHeader(EncodeHeader(hugeVideo), 0).has_value());
}

TEST(Protocol, RejectsOutOfOrderOrReplayedSequence) {
    MessageHeader h{MessageType::Ping, 0, 12, 5};
    EXPECT_FALSE(DecodeHeader(EncodeHeader(h), 4).has_value());
    EXPECT_FALSE(DecodeHeader(EncodeHeader(h), 6).has_value());
}

TEST(Protocol, ParserHandlesArbitraryChunking) {
    std::vector<std::uint8_t> stream;
    for (std::uint32_t i = 0; i < 20; ++i) {
        auto f = Frame(MessageType::Ping, i, Encode(PingMsg{i, static_cast<std::int64_t>(i) * 1000}));
        stream.insert(stream.end(), f.begin(), f.end());
    }
    for (std::size_t chunk : {1u, 3u, 7u, 16u, 29u, 1000u}) {
        MessageParser p;
        std::uint32_t got = 0;
        for (std::size_t off = 0; off < stream.size(); off += chunk) {
            const auto n = std::min(chunk, stream.size() - off);
            ASSERT_TRUE(p.Feed(std::span(stream).subspan(off, n)).has_value());
            while (true) {
                auto m = p.Next();
                ASSERT_TRUE(m.has_value());
                if (!*m) break;
                auto ping = DecodePing((*m)->payload);
                ASSERT_TRUE(ping.has_value());
                EXPECT_EQ(ping->id, got);
                ++got;
            }
        }
        EXPECT_EQ(got, 20u) << "chunk=" << chunk;
        EXPECT_EQ(p.Buffered(), 0u);
    }
}

TEST(Protocol, ParserFailsPermanentlyOnCorruption) {
    MessageParser p;
    auto f = Frame(MessageType::Ping, 0, Encode(PingMsg{1, 2}));
    f[0] = 'X';
    ASSERT_TRUE(p.Feed(f).has_value());
    EXPECT_FALSE(p.Next().has_value());
    EXPECT_FALSE(p.Feed(f).has_value());  // stays failed: connection must be closed
}

TEST(Protocol, PayloadRoundTrips) {
    HelloMsg hello;
    hello.clientName = "Living room PC";
    hello.clientNonce[0] = 42;
    auto h2 = DecodeHello(Encode(hello));
    ASSERT_TRUE(h2.has_value());
    EXPECT_EQ(h2->clientName, "Living room PC");
    EXPECT_EQ(h2->clientNonce[0], 42);

    StreamConfigMsg cfg{1, 1920, 1080, 60, 20000, 2560, 1440};
    auto c2 = DecodeStreamConfig(Encode(cfg));
    ASSERT_TRUE(c2.has_value());
    EXPECT_EQ(c2->sourceWidth, 2560);

    VideoFrameHeaderMsg vf{99, 123456, 123999, true};
    auto hdr = Encode(vf);
    std::vector<std::uint8_t> payload(hdr.begin(), hdr.end());
    payload.push_back(0x00);
    payload.push_back(0x00);
    payload.push_back(0x01);
    auto v2 = DecodeVideoFrameHeader(payload);
    ASSERT_TRUE(v2.has_value());
    EXPECT_EQ(v2->frameNumber, 99u);
    EXPECT_TRUE(v2->keyframe);

    AuthResultMsg ar;
    ar.status = AuthStatus::LockedOut;
    EXPECT_EQ(DecodeAuthResult(Encode(ar))->status, AuthStatus::LockedOut);

    ClientStatsMsg cs{6000, 5990, 5980, 3, 450, 120};
    EXPECT_EQ(DecodeClientStats(Encode(cs))->renderedFpsX100, 5980u);

    GameCatalogMsg cat;
    cat.games.push_back({"sample-game", "Sample Game", {0x89, 0x50, 0x4E, 0x47}});
    auto catDec = DecodeGameCatalog(Encode(cat));
    ASSERT_TRUE(catDec.has_value());
    ASSERT_EQ(catDec->games.size(), 1u);
    EXPECT_EQ(catDec->games[0].id, "sample-game");
    EXPECT_EQ(catDec->games[0].title, "Sample Game");
    EXPECT_EQ(catDec->games[0].artworkPng.size(), 4u);

    auto lgr = DecodeLaunchGameRequest(Encode(LaunchGameRequestMsg{"sample-game"}));
    ASSERT_TRUE(lgr.has_value());
    EXPECT_EQ(lgr->gameId, "sample-game");
    EXPECT_FALSE(DecodeLaunchGameRequest(Encode(LaunchGameRequestMsg{"../evil"})).has_value());

    auto ss = DecodeSessionStatus(Encode(SessionStatusMsg{GameSessionState::Playing, "sample-game", "Running"}));
    ASSERT_TRUE(ss.has_value());
    EXPECT_EQ(ss->state, GameSessionState::Playing);
    EXPECT_EQ(ss->gameId, "sample-game");

    auto ac = DecodeAudioConfig(Encode(AudioConfigMsg{1, 48000, 2, 20}));
    ASSERT_TRUE(ac.has_value());
    EXPECT_EQ(ac->sampleRate, 48000u);

    auto is = DecodeInputStatus(Encode(InputStatusMsg{true, "active"}));
    ASSERT_TRUE(is.has_value());
    EXPECT_TRUE(is->enabled);

    auto gp = DecodeGamepadState(Encode(GamepadStateMsg{0x1234, 10, 200, -1000, 2000, -32768, 32767}));
    ASSERT_TRUE(gp.has_value());
    EXPECT_EQ(gp->buttons, 0x1234u);
    EXPECT_EQ(gp->thumbRX, -32768);
}

TEST(Protocol, MalformedPayloadsAreRejected) {
    HelloMsg hello;
    hello.clientName = "ok";
    auto bytes = Encode(hello);
    bytes.push_back(0);  // trailing garbage
    EXPECT_FALSE(DecodeHello(bytes).has_value());

    hello.clientName = std::string("bad\x01name");
    EXPECT_FALSE(DecodeHello(Encode(hello)).has_value());  // control character

    hello.clientName = "";
    EXPECT_FALSE(DecodeHello(Encode(hello)).has_value());

    EXPECT_FALSE(DecodeChallenge(std::vector<std::uint8_t>(31)).has_value());
    EXPECT_FALSE(DecodeAuthResult(std::vector<std::uint8_t>(33, 9)).has_value());  // unknown status
    StreamConfigMsg cfg{4, 1920, 1080, 60, 1000, 1, 1};                              // R7.0: 1-3 (H.264/HEVC/AV1); 4 unknown
    EXPECT_FALSE(DecodeStreamConfig(Encode(cfg)).has_value());
    cfg = {1, 8, 8, 60, 1000, 1, 1};
    EXPECT_FALSE(DecodeStreamConfig(Encode(cfg)).has_value());
    auto vf = Encode(VideoFrameHeaderMsg{1, 2, 3, false});
    EXPECT_FALSE(DecodeVideoFrameHeader(vf).has_value());  // no bitstream
    EXPECT_FALSE(DecodeU8({}, 5).has_value());
    EXPECT_FALSE(DecodeU8(std::vector<std::uint8_t>{6}, 5).has_value());
    InputEventMsg in{9, 0, 0, 0, 0};
    EXPECT_FALSE(DecodeInputEvent(Encode(in)).has_value());
}

TEST(Protocol, RandomGarbageNeverCrashesTheParser) {
    std::mt19937 rng(1234);
    for (int iter = 0; iter < 2000; ++iter) {
        std::vector<std::uint8_t> junk(rng() % 256);
        for (auto& b : junk) b = static_cast<std::uint8_t>(rng());
        if (iter % 2 == 0 && junk.size() >= 4) {  // sometimes start with a valid magic
            const std::uint32_t magic = kMagic;
            std::memcpy(junk.data(), &magic, 4);
        }
        MessageParser p;
        if (!p.Feed(junk).has_value()) continue;
        for (int k = 0; k < 4; ++k) {
            auto m = p.Next();
            if (!m || !*m) break;
            // Any payload decoder must handle arbitrary bytes safely.
            (void)DecodeHello((*m)->payload);
            (void)DecodeStreamConfig((*m)->payload);
            (void)DecodeVideoFrameHeader((*m)->payload);
            (void)DecodeClientStats((*m)->payload);
            (void)DecodeInputEvent((*m)->payload);
        }
    }
    SUCCEED();
}

TEST(KeyframeGate, DropsDependentFramesUntilKeyframe) {
    KeyframeGate g;
    EXPECT_TRUE(g.Admit(true));
    EXPECT_TRUE(g.Admit(false));
    g.MarkBroken();
    EXPECT_FALSE(g.Admit(false));
    EXPECT_FALSE(g.Admit(false));
    EXPECT_TRUE(g.Admit(true));
    EXPECT_TRUE(g.Admit(false));
    EXPECT_EQ(g.Discarded(), 2u);
}

TEST(Protocol, V2SessionErrorAndScanCodeInputRoundTrip) {
    SessionStatusMsg s{GameSessionState::GameSelection, "peak-7739", "No capturable PEAK window", SessionError::WindowTimeout};
    auto d = DecodeSessionStatus(Encode(s));
    ASSERT_TRUE(d.has_value());
    EXPECT_EQ(d->error, SessionError::WindowTimeout);
    EXPECT_EQ(ToString(d->error), "window-timeout");
    auto bad = Encode(s);
    bad.back() = 200;  // unknown error code
    EXPECT_FALSE(DecodeSessionStatus(bad).has_value());

    InputEventMsg scan{kInputKeyScan, 0x1D | kScanExtended, 0, 0, 1};  // right Ctrl
    auto si = DecodeInputEvent(Encode(scan));
    ASSERT_TRUE(si.has_value());
    EXPECT_EQ(si->code, 0x1Du | kScanExtended);
    scan.code = 0;
    EXPECT_FALSE(DecodeInputEvent(Encode(scan)).has_value());
    scan.code = 0x2FF;
    EXPECT_FALSE(DecodeInputEvent(Encode(scan)).has_value());
}

TEST(Protocol, V1PeerHeaderIsRejectedWithUpdateHint) {
    MessageHeader h;
    h.type = MessageType::Ping;
    auto bytes = EncodeHeader(h);
    bytes[4] = 1;
    auto r = DecodeHeader(bytes, 0);
    ASSERT_FALSE(r.has_value());
    EXPECT_NE(r.error().message.find("update both"), std::string::npos);
}

#include "security/Invitation.h"

TEST(Pairing, InvitationRoundTripAndRejectsTampering) {
    const std::string fp(64, 'A');
    const auto text = orbit::security::FormatInvitation({"192.168.1.20", 47900, fp});
    EXPECT_EQ(text, "orbit://192.168.1.20:47900/pair?fp=" + fp);
    auto inv = orbit::security::ParseInvitation("  " + text + "\r\n");
    ASSERT_TRUE(inv.has_value());
    EXPECT_EQ(inv->address, "192.168.1.20");
    EXPECT_EQ(inv->port, 47900);
    EXPECT_EQ(inv->fingerprintHex, fp);
    auto lower = orbit::security::ParseInvitation("ORBIT://host-pc:47901/pair?fp=" + std::string(64, 'b'));
    ASSERT_TRUE(lower.has_value());
    EXPECT_EQ(lower->fingerprintHex, std::string(64, 'B'));
    using orbit::security::ParseInvitation;
    EXPECT_FALSE(ParseInvitation("http://192.168.1.20:47900/pair?fp=" + fp).has_value());
    EXPECT_FALSE(ParseInvitation("orbit://192.168.1.20:80/pair?fp=" + fp).has_value());          // privileged port
    EXPECT_FALSE(ParseInvitation("orbit://user@evil:47900/pair?fp=" + fp).has_value());          // user-info
    EXPECT_FALSE(ParseInvitation("orbit://192.168.1.20:47900/pair?fp=" + fp.substr(1)).has_value());
    EXPECT_FALSE(ParseInvitation("orbit://192.168.1.20:47900/pair?fp=" + std::string(63, 'A') + "G").has_value());
    EXPECT_FALSE(ParseInvitation("orbit://192.168.1.20/pair?fp=" + fp).has_value());
}
