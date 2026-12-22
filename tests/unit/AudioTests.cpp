#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include "audio/AudioPlayback.h"
#include "audio/OpusCodec.h"
#include "audio/ProcessLoopback.h"
#include "platform/Win32.h"

using namespace orbit;
using namespace orbit::audio;

TEST(AudioPipeline, OpusEncodeDecodeRoundTrip48kStereo) {
    auto enc = OpusAudioEncoder::Create(128000);
    ASSERT_TRUE(enc.has_value()) << enc.error().Describe();
    auto dec = OpusAudioDecoder::Create();
    ASSERT_TRUE(dec.has_value()) << dec.error().Describe();

    double phase = 0.0;
    const double step = 2.0 * 3.14159265358979323846 * 440.0 / kOpusSampleRate;
    std::vector<float> pcm(kOpusFrameSamplesPerChannel * kOpusChannels);
    double decodedEnergy = 0.0;
    for (int f = 0; f < 5; ++f) {
        for (std::size_t i = 0; i < kOpusFrameSamplesPerChannel; ++i) {
            const float s = static_cast<float>(0.3 * std::sin(phase));
            pcm[i * 2] = s;
            pcm[i * 2 + 1] = s;
            phase += step;
        }
        auto pkt = (*enc)->Encode(pcm);
        ASSERT_TRUE(pkt.has_value()) << pkt.error().Describe();
        EXPECT_GT(pkt->size(), 10u);
        EXPECT_LT(pkt->size(), 1500u);  // well below 7680 raw bytes

        auto out = (*dec)->Decode(*pkt);
        ASSERT_TRUE(out.has_value()) << out.error().Describe();
        EXPECT_EQ(out->size(), pcm.size());
        for (float v : *out) decodedEnergy += static_cast<double>(v) * v;
    }
    EXPECT_GT(decodedEnergy, 10.0);
}

TEST(AudioPipeline, JitterBufferBoundsCapacityAndDropsOldest) {
    AudioJitterBuffer buf;
    for (int i = 0; i < 10; ++i) {
        std::vector<float> pcm(kOpusFrameSamplesPerChannel * kOpusChannels, static_cast<float>(i));
        buf.Push(std::move(pcm));
    }
    EXPECT_EQ(buf.QueuedPackets(), AudioJitterBuffer::kMaxFrames);
    EXPECT_EQ(buf.Drops(), 4u);
    std::vector<float> first;
    ASSERT_TRUE(buf.Pop(first));
    EXPECT_FLOAT_EQ(first[0], 4.0f);  // oldest 0..3 dropped
}

TEST(AudioPipeline, ProcessLoopbackRejectsZeroAndDeadPidWithoutFallback) {
    platform::ComScope com;
    auto r0 = ProcessLoopbackCapture::Create(0);
    ASSERT_FALSE(r0.has_value());
    EXPECT_EQ(r0.error().code, ErrorCode::InvalidArgument);

    auto rDead = ProcessLoopbackCapture::Create(0x7FFFFFFEu);
    ASSERT_FALSE(rDead.has_value());
    EXPECT_EQ(rDead.error().code, ErrorCode::InvalidArgument);
}

TEST(AudioPipeline, JitterBufferPrebuffersAndCountsOneUnderrunPerStarvation) {
    AudioJitterBuffer buf;
    const std::vector<float> pkt(kOpusFrameSamplesPerChannel * kOpusChannels, 0.5f);
    std::vector<float> out;
    std::int64_t t = 1'000'000;
    buf.Push(pkt, t);
    EXPECT_FALSE(buf.Pop(out, t)) << "must wait for the 40 ms prebuffer";
    EXPECT_FALSE(buf.Playing());
    buf.Push(pkt, t += 20'000);
    ASSERT_TRUE(buf.Pop(out, t));
    ASSERT_TRUE(buf.Pop(out, t));
    // Many empty polls while starving = ONE event, not one per poll (the R2 metric bug).
    for (int i = 0; i < 50; ++i) EXPECT_FALSE(buf.Pop(out, t + i * 5'000));
    buf.Push(pkt, t += 30'000);  // source still streaming -> real underrun
    EXPECT_EQ(buf.Underruns(), 1u);
    EXPECT_EQ(buf.SourceGaps(), 0u);
    EXPECT_FALSE(buf.Pop(out, t)) << "re-prebuffers after starvation";
    buf.Push(pkt, t += 20'000);
    ASSERT_TRUE(buf.Pop(out, t));
    ASSERT_TRUE(buf.Pop(out, t));
    EXPECT_FALSE(buf.Pop(out, t));
    buf.Push(pkt, t += 2'000'000);  // game silent for 2 s -> not a glitch
    EXPECT_EQ(buf.Underruns(), 1u);
    EXPECT_EQ(buf.SourceGaps(), 1u);
    EXPECT_EQ(buf.PrebufferWaits(), 2u);
}

TEST(AudioPipeline, JitterBufferClearIsNotAnUnderrun) {
    AudioJitterBuffer buf;
    const std::vector<float> pkt(kOpusFrameSamplesPerChannel * kOpusChannels, 0.1f);
    std::vector<float> out;
    buf.Push(pkt, 1);
    buf.Push(pkt, 20'001);
    ASSERT_TRUE(buf.Pop(out, 20'001));
    ASSERT_TRUE(buf.Pop(out, 20'001));
    EXPECT_FALSE(buf.Pop(out, 25'000));  // starving
    buf.Clear();                         // e.g. game paused / switched
    buf.Push(pkt, 30'000);
    EXPECT_EQ(buf.Underruns(), 0u);
    EXPECT_EQ(buf.QueuedPackets(), 1u);
}
