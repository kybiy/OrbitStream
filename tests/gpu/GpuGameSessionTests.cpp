// A real game session end to end on this GPU: the coordinator launches OrbitSampleGame, captures its window and encodes the
// negotiated codec. Guards the R9.0 fix (until then every HEVC / AV1 session silently fell back to H.264).
#include "../unit/LoopbackHarness.h"

#include "platform/Win32.h"

namespace orbit {
namespace {

using namespace orbit::testing;

class GpuGameSession : public ::testing::TestWithParam<VideoCodec> {};

TEST_P(GpuGameSession, StreamsTheNegotiatedCodec) {
    DataDirSandbox sandbox("r91-gpu");
    net::WinsockScope wsa;
    wchar_t self[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, self, MAX_PATH);
    const auto game = std::filesystem::path(self).parent_path() / L"OrbitSampleGame.exe";
    ASSERT_TRUE(std::filesystem::exists(game));
    CoordHost h(47935, [](HostConfig& c) { c.allowRemoteInput = false; });
    h.coord->SetSessionRunnerForTesting({});  // the real one
    library::GameEntry e;
    e.id = "sample";
    e.title = "Sample";
    e.executablePath = game.wstring();
    e.launchArgs = L"--seconds 25";  // closes by itself even if the test dies
    e.attachIfRunning = false;
    ASSERT_TRUE(h.lib->AddGame(e).has_value());
    ASSERT_TRUE(h.server->Start().has_value());
    Peer c;
    std::atomic<bool> playing{false};
    c.onOther = [&](const net::Message& m) {
        if (m.header.type == net::MessageType::SessionStatus) playing = net::DecodeSessionStatus(m.payload)->state == net::GameSessionState::Playing;
    };
    ASSERT_TRUE(c.Connect(h, "r91-game"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 3000));
    const auto mask = static_cast<std::uint8_t>(kCodecMaskH264 | CodecMaskBit(GetParam()));
    h.coord->SetHostEncodeMask(mask);
    h.coord->SetClientCodecCaps({mask, 0});
    ASSERT_TRUE(c.ch->Send(net::MessageType::LaunchGameRequest, net::Encode(net::LaunchGameRequestMsg{"sample"})));
    EXPECT_TRUE(WaitFor([&] { return playing.load() && c.tcpVideo.load() >= 30; }, 20000)) << c.tcpVideo.load();
    EXPECT_EQ(h.coord->SessionCodec(), GetParam());
    std::printf("[R91-GPU] %s: %d frames\n", std::string(ToString(GetParam())).c_str(), c.tcpVideo.load());
    c.Close(true);
    EXPECT_TRUE(BackToListening(h, 10000));
}
INSTANTIATE_TEST_SUITE_P(Codecs, GpuGameSession, ::testing::Values(VideoCodec::H264, VideoCodec::HEVC, VideoCodec::AV1),
                         [](const auto& i) { return i.param == VideoCodec::H264 ? "H264" : i.param == VideoCodec::HEVC ? "HEVC" : "AV1"; });

}  // namespace
}  // namespace orbit
