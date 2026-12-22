// R9.0 "Mutar som local do Host", and what R9.1 kept after the Desktop mode was removed. Offline and simulated: the real
// playback devices are never muted here.
#include "LoopbackHarness.h"

#include <map>

#include "audio/HostAudioControl.h"
#include "client/ClientSettings.h"

namespace orbit {
namespace {

using namespace orbit::testing;

struct FakeEndpoints final : audio::IEndpointMute {
    struct State {
        std::wstring def = L"fone";
        std::map<std::wstring, bool> muted{{L"fone", false}, {L"hdmi", false}};
        bool failSet = false;
        std::filesystem::path sentinel;
        bool sentinelBeforeMute = true;
        int sets = 0;
    };
    std::shared_ptr<State> s;
    explicit FakeEndpoints(std::shared_ptr<State> st) : s(std::move(st)) {}
    Result<std::wstring> DefaultRenderId() override { return s->def; }
    Result<bool> GetMute(const std::wstring& id) override { return s->muted.at(id); }
    Status SetMute(const std::wstring& id, bool m) override {
        if (s->failSet || !s->muted.contains(id)) return MakeError(ErrorCode::Unavailable, "device gone");
        if (m && !std::filesystem::exists(s->sentinel)) s->sentinelBeforeMute = false;
        s->muted[id] = m;
        ++s->sets;
        return Ok();
    }
};

struct MuteRig {
    DataDirSandbox sandbox;
    std::shared_ptr<FakeEndpoints::State> s = std::make_shared<FakeEndpoints::State>();
    explicit MuteRig(const char* n) : sandbox(n) { s->sentinel = sandbox.dir / "audio_restore.txt"; }
    std::unique_ptr<audio::HostAudioControl> Make() { return std::make_unique<audio::HostAudioControl>(std::make_unique<FakeEndpoints>(s), s->sentinel); }
    [[nodiscard]] bool File() const { return std::filesystem::exists(s->sentinel); }
};
using MS = audio::HostMuteState;

TEST(R90HostMute, GameModeMutesAndAlwaysRestores) {
    MuteRig r("r90-mute1");
    auto c = r.Make();
    EXPECT_EQ(c->Update(false), MS::Off);
    EXPECT_EQ(r.s->sets, 0);
    EXPECT_EQ(c->Update(true), MS::Muted);
    EXPECT_TRUE(r.s->muted[L"fone"]);
    EXPECT_TRUE(r.s->sentinelBeforeMute);
    EXPECT_TRUE(r.File());
    EXPECT_EQ(c->Update(true), MS::Muted);
    EXPECT_EQ(r.s->sets, 1);
    r.s->def = L"hdmi";  // the user picked another output while playing: mute follows, the first one is restored
    EXPECT_EQ(c->Update(true), MS::Muted);
    EXPECT_FALSE(r.s->muted[L"fone"]);
    EXPECT_TRUE(r.s->muted[L"hdmi"]);
    EXPECT_EQ(c->Update(false), MS::Off);  // switched off in the settings mid-session
    EXPECT_FALSE(r.s->muted[L"hdmi"]);
    EXPECT_FALSE(r.File());
    EXPECT_EQ(c->Update(true), MS::Muted);
    c.reset();  // Host exit
    EXPECT_FALSE(r.s->muted[L"hdmi"]);
    EXPECT_FALSE(r.File());
}

TEST(R90HostMute, RespectsTheUsersOwnMuteAndFailures) {
    MuteRig r("r90-mute3");
    auto c = r.Make();
    r.s->muted[L"fone"] = true;
    EXPECT_EQ(c->Update(true), MS::AlreadyMuted);
    c->Restore();
    EXPECT_TRUE(r.s->muted[L"fone"]) << "the user's own mute must stay";
    EXPECT_EQ(r.s->sets, 0);
    r.s->muted[L"fone"] = false;
    r.s->failSet = true;
    EXPECT_EQ(c->Update(true), MS::Failed);
    r.s->failSet = false;
    c->Restore();
    EXPECT_FALSE(r.s->muted[L"fone"]);
    EXPECT_FALSE(r.File());
}

TEST(R90HostMute, CrashAndUnpluggedDeviceAreRepairedAtTheNextStart) {
    MuteRig r("r90-mute4");
    {
        auto c = r.Make();
        ASSERT_EQ(c->Update(true), MS::Muted);
        const std::string saved = ReadFile(r.s->sentinel);
        c.reset();
        // What a killed Host leaves: muted device + file.
        r.s->muted[L"fone"] = true;
        std::ofstream(r.s->sentinel, std::ios::binary) << saved;
    }
    r.s->failSet = true;  // device unplugged at the first start: the file waits
    EXPECT_FALSE(r.Make()->RecoverAfterCrash());
    EXPECT_TRUE(r.File());
    r.s->failSet = false;
    EXPECT_TRUE(r.Make()->RecoverAfterCrash());
    EXPECT_FALSE(r.s->muted[L"fone"]);
    EXPECT_FALSE(r.File());
    EXPECT_FALSE(r.Make()->RecoverAfterCrash());
    std::ofstream(r.s->sentinel, std::ios::binary) << "123\n";  // truncated file
    EXPECT_FALSE(r.Make()->RecoverAfterCrash());
    EXPECT_FALSE(r.File());
}

TEST(R91GameOnly, SettingsWrittenByR90StillLoad) {
    HostConfig c;
    for (const auto& [k, v] : {std::pair{"allow_desktop_mode", "true"}, {"clipboard_desktop", "true"}, {"clipboard_game", "false"}, {"audio_endpoint", "{0.0.0.00000000}.{abc}"}}) {
        EXPECT_TRUE(ApplyHostSetting(c, k, v).has_value()) << k;
    }
    EXPECT_FALSE(c.muteHostAudio);
    ASSERT_TRUE(ApplyHostSetting(c, "mute_host_audio", "true").has_value());
    EXPECT_TRUE(c.muteHostAudio);
    const auto s = client::ParseSettings("clipboard_desktop = true\nclipboard_game = true\nvolume = 40\n");
    EXPECT_EQ(s.volumePercent, 40);
}

TEST(R91GameOnly, RetiredMessageTypesAreDroppedWithoutDisconnecting) {
    for (std::uint8_t t = 69; t <= 72; ++t) {
        EXPECT_FALSE(net::IsKnownType(t));
        EXPECT_TRUE(net::IsRetiredType(t));
    }
    EXPECT_FALSE(net::IsRetiredType(68));
    EXPECT_FALSE(net::IsRetiredType(73));
    EXPECT_FALSE(net::IsKnownType(24));

    DataDirSandbox sandbox("r91-retired");
    net::WinsockScope wsa;
    CoordHost h(47931);
    ASSERT_TRUE(h.server->Start().has_value());
    Peer c;
    std::atomic<int> catalogs{0}, strange{0};
    std::atomic<bool> desktop{false};
    c.onOther = [&](const net::Message& m) {
        if (static_cast<std::uint8_t>(m.header.type) >= 69) ++strange;
        if (m.header.type == net::MessageType::GameCatalog) {
            if (const auto g = net::DecodeGameCatalog(m.payload)) {
                for (const auto& e : g->games) if (e.id == "orbit-desktop") desktop = true;
            }
            ++catalogs;
        }
    };
    ASSERT_TRUE(c.Connect(h, "r90-peer"));
    ASSERT_TRUE(WaitFor([&] { return h.server->Stats().state == host::SessionState::Streaming; }, 3000));
    for (std::uint8_t t = 69; t <= 72; ++t) {
        ASSERT_TRUE(c.ch->Send(static_cast<net::MessageType>(t), std::vector<std::uint8_t>(t == 72 ? 4000 : 8, 1)).has_value());
    }
    // What an R9.0 Client sends to open the Desktop: refused as an unknown game, and the session goes on.
    ASSERT_TRUE(c.ch->Send(net::MessageType::LaunchGameRequest, net::Encode(net::LaunchGameRequestMsg{"orbit-desktop"})));
    std::this_thread::sleep_for(500ms);
    EXPECT_FALSE(c.closed.load());
    EXPECT_EQ(h.server->Stats().state, host::SessionState::Streaming);
    EXPECT_EQ(strange.load(), 0);
    EXPECT_FALSE(desktop.load());
}

}  // namespace
}  // namespace orbit
