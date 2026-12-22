#include "audio/AudioPlayback.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <cstring>

#include "audio/OpusCodec.h"
#include "core/Clock.h"
#include "core/Log.h"
#include "platform/Win32.h"

namespace orbit::audio {

AudioJitterBuffer::AudioJitterBuffer(std::size_t maxFrames, std::size_t initialPrebuffer,
                                     std::size_t maxAdaptivePrebuffer) noexcept
    : maxFrames_(std::max<std::size_t>(maxFrames, 2)),
      minPrebuffer_(std::clamp<std::size_t>(initialPrebuffer, 1, maxFrames_)),
      maxPrebuffer_(std::clamp<std::size_t>(maxAdaptivePrebuffer == 0 ? minPrebuffer_ : maxAdaptivePrebuffer,
                                            minPrebuffer_, maxFrames_)),
      targetPrebuffer_(minPrebuffer_) {}

void AudioJitterBuffer::Push(std::vector<float> pcm) { Push(std::move(pcm), NowUs()); }
bool AudioJitterBuffer::Pop(std::vector<float>& out) { return Pop(out, NowUs()); }

void AudioJitterBuffer::Push(std::vector<float> pcm, std::int64_t nowUs) { Push(std::move(pcm), nowUs, 0); }

void AudioJitterBuffer::Push(std::vector<float> pcm, std::int64_t nowUs, std::int64_t sourceTsUs) {
    std::lock_guard lock(mutex_);
    if (starved_) {
        starved_ = false;
        const bool haveSource = sourceTsUs != 0 && lastSourceTsUs_ != 0;
        const bool sourceGap = haveSource ? (sourceTsUs - lastSourceTsUs_ > kSourceGapUs)
                                          : (lastPushUs_ != 0 && nowUs - lastPushUs_ > kSourceGapUs);
        if (sourceGap) {
            ++sourceGaps_;
        } else {
            ++underruns_;
            underrunHoldPops_ = kUnderrunHoldPops;  // R5.3: the cushion was needed: keep it for a while
            // Adaptively widen prebuffer target on real underruns (up to maxPrebuffer_)
            // so recurring network bursts are absorbed instead of triggering repeated glitches.
            if (targetPrebuffer_ < maxPrebuffer_) ++targetPrebuffer_;
            healthyStreak_ = 0;
        }
    } else if (playing_) {
        ++healthyStreak_;
        // After ~5 seconds (250 packets) of clean playback, gently step target back toward baseline.
        if (healthyStreak_ >= 250 && targetPrebuffer_ > minPrebuffer_) {
            --targetPrebuffer_;
            healthyStreak_ = 0;
        }
    }
    lastPushUs_ = nowUs;
    lastSourceTsUs_ = sourceTsUs;

    // Gentle clock-drift trim when Host produces slightly faster than Client consumes:
    // only active when adaptive buffering is enabled (maxPrebuffer_ > minPrebuffer_).
    // R5.3: kept only as the LegacyR52 mode (used for before/after comparisons); MinDepth control runs in Pop.
    if (maxPrebuffer_ > minPrebuffer_ && mode_ == DriftMode::LegacyR52 && playing_ &&
        queue_.size() > targetPrebuffer_ + 3) {
        ++highWatermarkStreak_;
        if (highWatermarkStreak_ >= 100 && queue_.size() > targetPrebuffer_ + 1) {
            queue_.pop_front();
            ++driftAdjustments_;
            highWatermarkStreak_ = 0;
        }
    } else {
        highWatermarkStreak_ = 0;
    }

    const bool depthControl = maxPrebuffer_ > minPrebuffer_ && mode_ == DriftMode::MinDepth;
    if (depthControl && queue_.size() + 1 >= maxFrames_) {
        // R5.3 soft cap: reaching the nominal cap starts a fast crossfaded trim back to the adaptive maximum
        // instead of throwing away a whole 20 ms packet (an audible gap). Hard drops only at 1.5x the cap.
        const std::size_t excess = queue_.size() + 1 - maxPrebuffer_;
        trimBudgetFrames_ = std::max(trimBudgetFrames_, excess * kOpusFrameSamplesPerChannel);
        trimPerPacket_ = kTrimFramesFast;
    }
    const std::size_t hardCap = depthControl ? maxFrames_ + maxFrames_ / 2 : maxFrames_;
    if (queue_.size() >= hardCap) {
        queue_.pop_front();
        ++drops_;
    }
    queue_.push_back(std::move(pcm));
}

bool AudioJitterBuffer::Pop(std::vector<float>& out, std::int64_t /*nowUs*/) {
    std::lock_guard lock(mutex_);
    if (!playing_) {
        if (queue_.size() < targetPrebuffer_) return false;
        playing_ = true;
        ++prebufferStarts_;
    }
    if (queue_.empty()) {
        playing_ = false;
        starved_ = true;
        healthyStreak_ = 0;
        ResetControlLocked();  // an underrun proves the cushion was needed: restart the horizon
        return false;
    }
    out = std::move(queue_.front());
    queue_.pop_front();
    ControlOnPopLocked(out);
    return true;
}

void AudioJitterBuffer::ResetControlLocked() noexcept {
    windowPops_ = 0;
    windowMin_ = SIZE_MAX;
    trimBudgetFrames_ = 0;
    floorCount_ = 0;
    floorIdx_ = 0;
}

void AudioJitterBuffer::ControlOnPopLocked(std::vector<float>& out) {
    if (maxPrebuffer_ <= minPrebuffer_ || mode_ != DriftMode::MinDepth) return;
    windowMin_ = std::min(windowMin_, queue_.size());
    if (underrunHoldPops_ > 0) --underrunHoldPops_;
    if (++windowPops_ >= kControlWindowPops) {
        lastWindowMin_ = windowMin_;
        floors_[floorIdx_] = windowMin_;
        floorIdx_ = (floorIdx_ + 1) % kHorizonWindows;
        floorCount_ = std::min(floorCount_ + 1, kHorizonWindows);
        // In steady state the post-pop depth floor is target-1 packets. A floor that stayed ABOVE the
        // target in every window of the horizon (~8 s, longer than the period of recurring stalls or
        // clumps that the cushion must absorb) was never needed: it is standing latency.
        std::size_t horizonMin = SIZE_MAX;
        for (std::size_t i = 0; i < floorCount_; ++i) horizonMin = std::min(horizonMin, floors_[i]);
        if (underrunHoldPops_ == 0 && floorCount_ == kHorizonWindows && horizonMin > targetPrebuffer_) {
            trimBudgetFrames_ = (horizonMin - targetPrebuffer_) * kOpusFrameSamplesPerChannel;
            trimPerPacket_ = horizonMin > targetPrebuffer_ + 2 ? kTrimFramesFast : kTrimFramesSlow;
        } else if (windowMin_ > maxPrebuffer_ + 1) {
            // Emergency: a whole window with a floor above the adaptive maximum (+20 ms) is heading for the
            // overflow cap (the R5.2 ratchet). Pull it back to the adaptive maximum now; the horizon rule
            // takes it the rest of the way only if the cushion proves unnecessary.
            trimBudgetFrames_ = (windowMin_ - maxPrebuffer_) * kOpusFrameSamplesPerChannel;
            trimPerPacket_ = kTrimFramesFast;
        } else if (queue_.size() <= maxPrebuffer_) {
            trimBudgetFrames_ = 0;  // keep a pending soft-cap trim while still above the adaptive maximum
        }
        windowPops_ = 0;
        windowMin_ = SIZE_MAX;
    }
    if (trimBudgetFrames_ > 0) {
        const std::size_t removed = SpliceTrim(out, std::min(trimBudgetFrames_, trimPerPacket_));
        if (removed > 0) {
            trimBudgetFrames_ -= std::min(trimBudgetFrames_, removed);
            trimmedFrames_ += removed;
            ++driftAdjustments_;
        }
    }
}

std::size_t AudioJitterBuffer::SpliceTrim(std::vector<float>& pcm, std::size_t dropFrames) {
    constexpr std::size_t ch = kOpusChannels;
    constexpr std::size_t F = kSpliceCrossfadeFrames;
    const std::size_t n = pcm.size() / ch;
    if (dropFrames == 0 || n < dropFrames + 2 * F + 2) return 0;
    const std::size_t m = (n - dropFrames - F) / 2;  // start of the crossfade in the output
    std::vector<float> out;
    out.reserve((n - dropFrames) * ch);
    out.insert(out.end(), pcm.begin(), pcm.begin() + static_cast<std::ptrdiff_t>(m * ch));
    for (std::size_t i = 0; i < F; ++i) {
        const float w = (static_cast<float>(i) + 0.5f) / static_cast<float>(F);
        for (std::size_t c = 0; c < ch; ++c) {
            const float a = pcm[(m + i) * ch + c];
            const float b = pcm[(m + dropFrames + i) * ch + c];
            out.push_back(a * (1.0f - w) + b * w);
        }
    }
    out.insert(out.end(), pcm.begin() + static_cast<std::ptrdiff_t>((m + dropFrames + F) * ch),
               pcm.begin() + static_cast<std::ptrdiff_t>(n * ch));
    pcm.swap(out);
    return dropFrames;
}

void AudioJitterBuffer::SetDriftMode(DriftMode mode) {
    std::lock_guard lock(mutex_);
    mode_ = mode;
    ResetControlLocked();
    highWatermarkStreak_ = 0;
}

AudioJitterBuffer::DriftMode AudioJitterBuffer::Mode() const {
    std::lock_guard lock(mutex_);
    return mode_;
}

double AudioJitterBuffer::TrimmedMs() const noexcept {
    return static_cast<double>(trimmedFrames_.load()) * 1000.0 / kOpusSampleRate;
}

double AudioJitterBuffer::LastWindowMinDepthMs() const {
    std::lock_guard lock(mutex_);
    return static_cast<double>(lastWindowMin_ * kOpusFrameMs);
}

void AudioJitterBuffer::Clear() {
    std::lock_guard lock(mutex_);
    ResetControlLocked();
    underrunHoldPops_ = 0;
    queue_.clear();
    playing_ = false;
    starved_ = false;  // an intentional reset (pause, game switch) is never an underrun
    healthyStreak_ = 0;
    highWatermarkStreak_ = 0;
    targetPrebuffer_ = minPrebuffer_;
    lastPushUs_ = 0;
    lastSourceTsUs_ = 0;
}

void AudioJitterBuffer::ResetSessionStats() {
    std::lock_guard lock(mutex_);
    ResetControlLocked();
    underrunHoldPops_ = 0;
    lastWindowMin_ = 0;
    queue_.clear();
    playing_ = false;
    starved_ = false;
    healthyStreak_ = 0;
    highWatermarkStreak_ = 0;
    targetPrebuffer_ = minPrebuffer_;
    lastPushUs_ = 0;
    lastSourceTsUs_ = 0;
    drops_ = 0;
    underruns_ = 0;
    sourceGaps_ = 0;
    prebufferStarts_ = 0;
    driftAdjustments_ = 0;
    trimmedFrames_ = 0;
}

std::size_t AudioJitterBuffer::TargetPackets() const {
    std::lock_guard lock(mutex_);
    return targetPrebuffer_;
}

double AudioJitterBuffer::TargetBufferMs() const {
    std::lock_guard lock(mutex_);
    return static_cast<double>(targetPrebuffer_ * kOpusFrameMs);
}

bool AudioJitterBuffer::Playing() const {
    std::lock_guard lock(mutex_);
    return playing_;
}

std::size_t AudioJitterBuffer::QueuedPackets() const {
    std::lock_guard lock(mutex_);
    return queue_.size();
}

double AudioJitterBuffer::BufferedMs() const {
    std::lock_guard lock(mutex_);
    std::size_t samples = 0;
    for (const auto& q : queue_) samples += q.size() / kOpusChannels;
    return static_cast<double>(samples) * 1000.0 / kOpusSampleRate;
}

// ---------------------------------------------------------------------------

Result<std::unique_ptr<AudioPlayback>> AudioPlayback::Create() {
    std::unique_ptr<AudioPlayback> p(new AudioPlayback());
    p->thread_ = std::jthread([raw = p.get()](std::stop_token st) { raw->Run(st); });
    return p;
}

AudioPlayback::~AudioPlayback() {
    if (thread_.joinable()) {
        thread_.request_stop();
        thread_.join();
    }
}

void AudioPlayback::PushDecodedPcm(std::vector<float> pcm, std::int64_t sourceTsUs) {
    buffer_.Push(std::move(pcm), NowUs(), sourceTsUs);
}
void AudioPlayback::Clear() { buffer_.Clear(); }
void AudioPlayback::ResetSessionStats() {
    buffer_.ResetSessionStats();
    played_ = 0;
}

void AudioPlayback::SetVolume(float volume01) noexcept { volume_.store(std::clamp(volume01, 0.0f, 1.0f)); }
void AudioPlayback::SetMuted(bool muted) noexcept { muted_.store(muted); }

AudioPlaybackStats AudioPlayback::Stats() const {
    return AudioPlaybackStats{
        buffer_.BufferedMs(),
        buffer_.TargetBufferMs(),
        played_.load(),
        buffer_.Underruns(),
        buffer_.Drops(),
        buffer_.SourceGaps(),
        buffer_.PrebufferWaits(),
        buffer_.DriftAdjustments(),
        buffer_.TrimmedMs(),
        buffer_.LastWindowMinDepthMs(),
        muted_.load(),
        volume_.load(),
    };
}

void AudioPlayback::Run(std::stop_token stop) {
    platform::SetCurrentThreadName(L"orbit-audio-play");
    platform::ComScope com;

    while (!stop.stop_requested()) {
        platform::ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }
        platform::ComPtr<IMMDevice> device;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }
        platform::ComPtr<IAudioClient> client;
        if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client))) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        WAVEFORMATEXTENSIBLE wfx{};
        wfx.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        wfx.Format.nChannels = kOpusChannels;
        wfx.Format.nSamplesPerSec = kOpusSampleRate;
        wfx.Format.wBitsPerSample = 32;
        wfx.Format.nBlockAlign = static_cast<WORD>(kOpusChannels * 4);
        wfx.Format.nAvgBytesPerSec = kOpusSampleRate * wfx.Format.nBlockAlign;
        wfx.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        wfx.Samples.wValidBitsPerSample = 32;
        wfx.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
        wfx.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

        constexpr REFERENCE_TIME kBuf100ns = 400'000;  // 40 ms shared-mode device buffer
        if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                      AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                      kBuf100ns, 0, &wfx.Format, nullptr))) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }
        UINT32 bufFrames = 0;
        client->GetBufferSize(&bufFrames);
        platform::ComPtr<IAudioRenderClient> render;
        if (FAILED(client->GetService(IID_PPV_ARGS(&render))) || FAILED(client->Start())) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        // R5.2: Keep WASAPI hardware padding smoothly paced around ~20 ms (960 frames)
        // instead of draining the entire 40 ms device buffer in one shot and immediately
        // emptying AudioJitterBuffer on startup/recovery.
        const UINT32 targetPaddingFrames = std::min<UINT32>(bufFrames, kOpusFrameSamplesPerChannel);  // 20 ms
        platform::PrecisionSleeper sleeper;
        std::vector<float> current;
        std::size_t currentSamplePos = 0;
        bool deviceLost = false;
        while (!stop.stop_requested()) {
            UINT32 padding = 0;
            const HRESULT hrPad = client->GetCurrentPadding(&padding);
            if (hrPad == AUDCLNT_E_DEVICE_INVALIDATED || FAILED(hrPad)) {
                deviceLost = true;
                break;
            }
            const UINT32 availFrames = bufFrames > padding ? bufFrames - padding : 0;
            // Only pull up to targetPaddingFrames - padding so the jitter margin stays
            // inside AudioJitterBuffer rather than being swallowed by the WASAPI endpoint.
            const UINT32 desiredFrames = padding < targetPaddingFrames ? (targetPaddingFrames - padding) : 0;
            const UINT32 writeFrames = std::min(availFrames, desiredFrames);
            if (writeFrames > 0) {
                BYTE* dst = nullptr;
                const HRESULT hrBuf = render->GetBuffer(writeFrames, &dst);
                if (hrBuf == AUDCLNT_E_DEVICE_INVALIDATED || FAILED(hrBuf)) {
                    deviceLost = true;
                    break;
                }
                auto* out = reinterpret_cast<float*>(dst);
                const float gain = muted_.load() ? 0.0f : volume_.load();
                const std::size_t neededFloats = static_cast<std::size_t>(writeFrames) * kOpusChannels;
                std::size_t written = 0;
                while (written < neededFloats) {
                    if (currentSamplePos >= current.size()) {
                        if (!buffer_.Pop(current)) {
                            std::fill(out + written, out + neededFloats, 0.0f);
                            break;
                        }
                        currentSamplePos = 0;
                    }
                    const std::size_t copyN = std::min(neededFloats - written, current.size() - currentSamplePos);
                    if (gain == 0.0f) {
                        std::fill(out + written, out + written + copyN, 0.0f);
                    } else if (gain == 1.0f) {
                        std::memcpy(out + written, current.data() + currentSamplePos, copyN * sizeof(float));
                    } else {
                        for (std::size_t i = 0; i < copyN; ++i) {
                            out[written + i] = current[currentSamplePos + i] * gain;
                        }
                    }
                    written += copyN;
                    currentSamplePos += copyN;
                }
                if (written > 0) ++played_;
                render->ReleaseBuffer(writeFrames, 0);
            }
            sleeper.SleepUntilUs(NowUs() + 4000);
        }
        client->Stop();
        if (deviceLost && !stop.stop_requested()) {
            ORBIT_LOG_WARN("audio", "playback audio device invalidated; recovering...");
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }
}

}  // namespace orbit::audio
