#include <gtest/gtest.h>

#include "core/Config.h"

using namespace orbit;

TEST(Config, DefaultsAreValid) {
    EXPECT_TRUE(HostConfig{}.Validate().has_value());
    EXPECT_TRUE(ClientConfig{}.Validate().has_value());
}

TEST(Config, RejectsOddAndOutOfRangeResolution) {
    VideoConfig v;
    v.width = 1281;
    EXPECT_EQ(v.Validate().error().code, ErrorCode::InvalidArgument);
    v.width = 100;
    EXPECT_FALSE(v.Validate().has_value());
    v.width = 1280;
    v.height = 99999;
    EXPECT_FALSE(v.Validate().has_value());
}

TEST(Config, RejectsBadFpsAndBitrate) {
    VideoConfig v;
    v.fps = 0;
    EXPECT_FALSE(v.Validate().has_value());
    v.fps = 60;
    v.bitrateKbps = 10;
    EXPECT_FALSE(v.Validate().has_value());
}

TEST(Config, EveryNvencCodecIsAcceptedAndUnimplementedBackendsAreReported) {
    VideoConfig v;
    for (const auto c : {VideoCodec::HEVC, VideoCodec::AV1, VideoCodec::H264}) {
        v.codec = c;
        EXPECT_TRUE(v.Validate().has_value()) << ToString(c);
    }
    v.encoder = EncoderBackend::Software;  // must not silently pretend to be hardware
    EXPECT_EQ(v.Validate().error().code, ErrorCode::NotSupported);
}

TEST(Config, NonLoopbackBindIsRefusedUntilSecureTransportExists) {
    HostConfig h;
    h.bindAddress = "0.0.0.0";
    EXPECT_EQ(h.Validate().error().code, ErrorCode::PermissionDenied);
    h.bindAddress = "192.168.1.10";
    EXPECT_EQ(h.Validate().error().code, ErrorCode::PermissionDenied);
    ClientConfig c;
    c.hostAddress = "10.0.0.2";
    EXPECT_EQ(c.Validate().error().code, ErrorCode::PermissionDenied);
}

TEST(Config, BitratePresets) {
    EXPECT_EQ(BitratePresetKbps("low"), 6000u);
    EXPECT_EQ(BitratePresetKbps("ultra"), 35000u);
    EXPECT_FALSE(BitratePresetKbps("insane").has_value());
}

TEST(Config, ParsesKeyValueTextAndAppliesSettings) {
    auto kv = ParseKeyValueText("# comment\nwidth = 1280\nheight=720 # trailing\n\nfps = 30\nbitrate = medium\n");
    ASSERT_TRUE(kv.has_value());
    HostConfig h;
    for (const auto& [k, v] : *kv) ASSERT_TRUE(ApplyHostSetting(h, k, v).has_value()) << k;
    EXPECT_EQ(h.video.width, 1280u);
    EXPECT_EQ(h.video.height, 720u);
    EXPECT_EQ(h.video.fps, 30u);
    EXPECT_EQ(h.video.bitrateKbps, 12000u);
    EXPECT_TRUE(h.Validate().has_value());
}

TEST(Config, RejectsMalformedConfig) {
    EXPECT_FALSE(ParseKeyValueText("width 1280").has_value());
    EXPECT_FALSE(ParseKeyValueText(" = 5").has_value());
    HostConfig h;
    EXPECT_FALSE(ApplyHostSetting(h, "widht", "1280").has_value());  // unknown key
    EXPECT_FALSE(ApplyHostSetting(h, "fps", "sixty").has_value());
    EXPECT_FALSE(ApplyHostSetting(h, "fps", "-1").has_value());
    EXPECT_FALSE(ApplyHostSetting(h, "port", "70000").has_value());
    EXPECT_FALSE(ApplyHostSetting(h, "fps", "60abc").has_value());
}

TEST(Config, ParseUIntBounds) {
    EXPECT_EQ(*ParseUInt("42", 0, 100), 42u);
    EXPECT_FALSE(ParseUInt("", 0, 100).has_value());
    EXPECT_FALSE(ParseUInt("101", 0, 100).has_value());
    EXPECT_FALSE(ParseUInt("99999999999999999999", 0, 100).has_value());
}
