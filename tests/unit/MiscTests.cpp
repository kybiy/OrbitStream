#include <gtest/gtest.h>

#include "core/CommandLine.h"
#include "core/Geometry.h"
#include "core/Json.h"
#include "core/Stats.h"
#include "diagnostics/LatencyBarcode.h"

using namespace orbit;

TEST(Geometry, LetterboxAndPillarbox) {
    EXPECT_EQ(FitPreservingAspect(2560, 1440, 1920, 1080), (Rect{0, 0, 1920, 1080}));
    const Rect wide = FitPreservingAspect(1920, 1080, 1000, 1000);  // letterbox
    EXPECT_EQ(wide.Width(), 1000);
    EXPECT_EQ(wide.Height(), 562);
    EXPECT_EQ(wide.top, 218);
    const Rect tall = FitPreservingAspect(1080, 1920, 1920, 1080);  // pillarbox
    EXPECT_EQ(tall.Height(), 1080);
    EXPECT_EQ(tall.Width(), 606);
    EXPECT_EQ(tall.left % 2, 0);
    EXPECT_EQ(FitPreservingAspect(0, 10, 10, 10), Rect{});
}

TEST(LatencyBarcode, EncodeDecodeAndExpand) {
    using B = diagnostics::LatencyBarcode;
    for (std::uint64_t us : {0ull, 1ull, 123456789ull, 0xFFFFFFFFFFull, 987654321012ull}) {
        bool blocks[B::kBlocks];
        for (int i = 0; i < B::kBlocks; ++i) blocks[i] = B::BlockIsWhite(us, i);
        auto v = B::Decode(blocks);
        ASSERT_TRUE(v.has_value());
        EXPECT_EQ(*v, us & B::kMask);
    }
    bool blocks[B::kBlocks];
    for (int i = 0; i < B::kBlocks; ++i) blocks[i] = B::BlockIsWhite(42, i);
    blocks[10] = !blocks[10];  // single bit error -> parity mismatch
    EXPECT_FALSE(B::Decode(blocks).has_value());
    blocks[10] = !blocks[10];
    blocks[0] = false;  // missing start marker
    EXPECT_FALSE(B::Decode(blocks).has_value());

    const std::int64_t t = (5ll << 40) + 1000;
    EXPECT_EQ(B::Expand(static_cast<std::uint64_t>(t - 500) & B::kMask, t), t - 500);
    EXPECT_EQ(B::Expand(B::kMask, (5ll << 40) + 10), (5ll << 40) - 1);  // wrapped across the 40-bit boundary
}

TEST(Json, WritesValidEscapedJson) {
    JsonWriter j;
    j.BeginObject().Field("name", "a\"b\\c\n").Field("n", 5).Field("ok", true).Field("x", 1.5);
    j.Key("list").BeginArray().Value(1).Value("two").Null().EndArray().EndObject();
    EXPECT_EQ(j.Str(), R"({"name":"a\"b\\c\n","n":5,"ok":true,"x":1.500,"list":[1,"two",null]})");
}

TEST(CommandLine, ParsesDeclaredOptionsAndRejectsUnknown) {
    CommandLine cli;
    cli.Option("fps").Flag("fullscreen");
    ASSERT_TRUE(cli.Parse({"--fps", "60", "--fullscreen"}).has_value());
    EXPECT_EQ(*cli.Get("fps"), "60");
    EXPECT_TRUE(cli.Has("fullscreen"));

    CommandLine c2;
    c2.Option("fps");
    EXPECT_FALSE(c2.Parse({"--fsp", "60"}).has_value());
    CommandLine c3;
    c3.Option("fps");
    EXPECT_FALSE(c3.Parse({"--fps"}).has_value());
    CommandLine c4;
    EXPECT_FALSE(c4.Parse({"stray"}).has_value());
}

TEST(Stats, RateMeterReportsZeroWhenIdle) {
    RateMeter r;
    EXPECT_EQ(r.PerSecond(), 0.0);
    r.Add(10);
    EXPECT_EQ(r.Total(), 10u);
}
