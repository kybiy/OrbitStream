#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

#include "core/Result.h"

namespace orbit::audio {

struct AudioPlaybackStats {
    double bufferMs = 0.0;
    double targetBufferMs = 0.0;        // R5.2: current adaptive prebuffer/target depth
    std::uint64_t framesPlayed = 0;
    std::uint64_t underruns = 0;        // starvation while the source was still sending (audible glitch)
    std::uint64_t droppedOverflow = 0;
    std::uint64_t sourceGaps = 0;       // the game went silent (host sent nothing): not a glitch
    std::uint64_t prebufferWaits = 0;   // times playback (re)started after filling the prebuffer
    std::uint64_t driftAdjustments = 0; // R5.2: gentle excess-buffer trims for Host/Client clock drift
    double trimmedMs = 0.0;             // R5.3: total audio time removed by the depth controller (crossfaded splices)
    double minDepthMs = 0.0;            // R5.3: minimum queue depth over the last control window
    bool muted = false;
    float volume = 1.0f;
};

// Bounded jitter buffer + WASAPI shared-mode stereo 48 kHz float32 playback.
// Separates buffering logic (testable without an audio device) from WASAPI render.
//
// States: Buffering (output silence until kPrebufferPackets are queued) -> Playing. When the
// queue runs dry while Playing it returns to Buffering and records ONE starvation event. The
// event is classified when the next packet arrives: if the gap between consecutive packets was
// short the source was still streaming (a real underrun = audible glitch); if it was long the
// game simply produced no audio (process loopback sends nothing during silence).
class AudioJitterBuffer {
public:
    static constexpr std::size_t kMaxFrames = 6;          // 6 * 20 ms = 120 ms default max buffer
    static constexpr std::size_t kPrebufferPackets = 2;   // 40 ms default prebuffer
    static constexpr std::int64_t kSourceGapUs = 120'000; // packet gap above this = source silent

    explicit AudioJitterBuffer(std::size_t maxFrames = kMaxFrames, std::size_t initialPrebuffer = kPrebufferPackets,
                               std::size_t maxAdaptivePrebuffer = 0) noexcept;

    void Push(std::vector<float> pcm);
    bool Pop(std::vector<float>& out);
    void Push(std::vector<float> pcm, std::int64_t nowUs);
    // R5.3: with the Host capture timestamp (AudioFrameHeader.timestampUs) a starvation is classified by the
    // SOURCE gap: a continuous source (delta < kSourceGapUs) means the network stalled -> real underrun,
    // even when the stall itself was longer than kSourceGapUs. 0 = unknown (falls back to arrival gap).
    void Push(std::vector<float> pcm, std::int64_t nowUs, std::int64_t sourceTsUs);
    bool Pop(std::vector<float>& out, std::int64_t nowUs);
    void Clear();
    void ResetSessionStats();  // R5.4.2: clears buffer + zeroes per-session counters on new session/reconnect

    [[nodiscard]] bool Playing() const;
    [[nodiscard]] std::uint64_t Underruns() const noexcept { return underruns_.load(); }
    [[nodiscard]] std::uint64_t SourceGaps() const noexcept { return sourceGaps_.load(); }
    [[nodiscard]] std::uint64_t PrebufferWaits() const noexcept { return prebufferStarts_.load(); }
    [[nodiscard]] std::uint64_t DriftAdjustments() const noexcept { return driftAdjustments_.load(); }
    [[nodiscard]] std::size_t TargetPackets() const;
    [[nodiscard]] double TargetBufferMs() const;

    [[nodiscard]] std::size_t QueuedPackets() const;
    [[nodiscard]] double BufferedMs() const;
    [[nodiscard]] std::uint64_t Drops() const noexcept { return drops_.load(); }

    // R5.3 depth control (only active in adaptive mode, i.e. maxAdaptivePrebuffer > initialPrebuffer;
    // the default constructor keeps the original fixed-buffer behavior).
    //  - LegacyR52: R5.2 rule (trim one whole packet only after 100 consecutive pushes above target+3).
    //  - MinDepth:  track the minimum post-pop queue depth over a ~1 s window; any depth that stayed above
    //               the target for every window of the last ~8 s is standing latency (clock drift or a burst that landed
    //               after a stall), so it is removed smoothly with short crossfaded splices inside packets.
    enum class DriftMode : std::uint8_t { LegacyR52, MinDepth };
    static constexpr std::size_t kControlWindowPops = 50;     // ~1 s of 20 ms packets
    static constexpr std::size_t kHorizonWindows = 8;         // excess = min floor over the last ~8 s
    static constexpr std::size_t kUnderrunHoldPops = 1500;    // no horizon trims for ~30 s after a real underrun
    static constexpr std::size_t kSpliceCrossfadeFrames = 48; // 1 ms linear crossfade at each splice
    static constexpr std::size_t kTrimFramesSlow = 48;        // 1 ms removed per 20 ms packet (5 %)
    static constexpr std::size_t kTrimFramesFast = 120;       // 2.5 ms per packet when excess > 2 packets
    void SetDriftMode(DriftMode mode);
    [[nodiscard]] DriftMode Mode() const;
    [[nodiscard]] double TrimmedMs() const noexcept;
    [[nodiscard]] double LastWindowMinDepthMs() const;

    // Removes `dropFrames` frames from the middle of an interleaved stereo packet with a linear crossfade
    // between the two sides of the cut (no click). Returns the frames actually removed (0 if too short).
    static std::size_t SpliceTrim(std::vector<float>& pcm, std::size_t dropFrames);

private:
    void ControlOnPopLocked(std::vector<float>& out);
    const std::size_t maxFrames_;
    const std::size_t minPrebuffer_;
    const std::size_t maxPrebuffer_;
    mutable std::mutex mutex_;
    std::deque<std::vector<float>> queue_;
    std::atomic<std::uint64_t> drops_{0};
    std::size_t targetPrebuffer_ = kPrebufferPackets;
    std::uint32_t healthyStreak_ = 0;
    std::uint32_t highWatermarkStreak_ = 0;
    bool playing_ = false;
    bool starved_ = false;           // ran dry while playing; classified on the next Push
    std::int64_t lastPushUs_ = 0;
    std::int64_t lastSourceTsUs_ = 0;
    std::atomic<std::uint64_t> underruns_{0}, sourceGaps_{0}, prebufferStarts_{0}, driftAdjustments_{0};
    DriftMode mode_ = DriftMode::MinDepth;
    std::size_t windowPops_ = 0;
    std::size_t windowMin_ = SIZE_MAX;
    std::size_t lastWindowMin_ = 0;
    std::size_t floors_[kHorizonWindows] = {};
    std::size_t floorCount_ = 0, floorIdx_ = 0;
    std::size_t underrunHoldPops_ = 0;
    void ResetControlLocked() noexcept;
    std::size_t trimBudgetFrames_ = 0;
    std::size_t trimPerPacket_ = kTrimFramesSlow;
    std::atomic<std::uint64_t> trimmedFrames_{0};
};

class AudioPlayback {
public:
    static Result<std::unique_ptr<AudioPlayback>> Create();
    ~AudioPlayback();
    AudioPlayback(const AudioPlayback&) = delete;
    AudioPlayback& operator=(const AudioPlayback&) = delete;

    void PushDecodedPcm(std::vector<float> pcm, std::int64_t sourceTsUs = 0);
    void Clear();
    void ResetSessionStats();

    void SetVolume(float volume01) noexcept;
    void SetMuted(bool muted) noexcept;
    [[nodiscard]] float Volume() const noexcept { return volume_.load(); }
    [[nodiscard]] bool Muted() const noexcept { return muted_.load(); }
    [[nodiscard]] AudioPlaybackStats Stats() const;

public:
    // R5.3: nominal cap 12 (240 ms, soft; hard 360 ms), prebuffer 3 (60 ms), adaptive max 7 (140 ms). The
    // MinDepth controller removes any depth the last ~8 s proved unnecessary, so the larger adaptive max only
    // costs latency while real stalls keep causing underruns.
    static constexpr std::size_t kMaxFrames = 12, kPrebuffer = 3, kMaxAdaptivePrebuffer = 7;

private:
    AudioPlayback() : buffer_(kMaxFrames, kPrebuffer, kMaxAdaptivePrebuffer) {}
    void Run(std::stop_token stop);

    AudioJitterBuffer buffer_;
    std::atomic<float> volume_{1.0f};
    std::atomic<bool> muted_{false};
    std::atomic<std::uint64_t> played_{0};
    std::jthread thread_;
};

}  // namespace orbit::audio
