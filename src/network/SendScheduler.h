#pragma once

// R5.2 Unified priority send scheduler for the shared TCP/TLS stream.
//
// Priority order (strictly drained before each atomic MessageChannel::Send):
//   0. Control (Ping, Pong, InputStatus, InputDiagnostics, StreamConfig, SessionStatus)
//   1. Audio   (small 20 ms Opus packets; never starved behind queued video frames)
//   2. Video   (CodecAwareVideoQueue; preserves strict H.264 IDR/P-frame order)
//
// Preserves atomic TLS framing and H.264 dependency chains while eliminating
// head-of-line priority inversion of Ping/Pong and Audio behind bulk Video writes.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>
#include <vector>

#include "network/Protocol.h"
#include "network/VideoQueue.h"

namespace orbit::net {

enum class SendPriority : std::uint8_t {
    Control = 0,
    Audio = 1,
    Video = 2,
};

struct PriorityControlItem {
    MessageType type{};
    std::vector<std::uint8_t> payload;
    std::int64_t enqueuedUs = 0;
};

template <class AudioT, class VideoT>
class PrioritySendScheduler {
public:
    struct PoppedItem {
        SendPriority priority = SendPriority::Control;
        std::optional<PriorityControlItem> control;
        std::optional<AudioT> audio;
        std::optional<typename CodecAwareVideoQueue<VideoT>::Entry> video;
        VideoQueuePopResult videoMeta{};
    };

    explicit PrioritySendScheduler(std::size_t videoCapacity = 3, std::int64_t videoMaxAgeUs = 120'000,
                                   std::int64_t keyframeCooldownUs = 300'000, std::size_t audioCapacity = 16,
                                   std::size_t controlCapacity = 64) noexcept
        : videoQueue_(videoCapacity, videoMaxAgeUs, keyframeCooldownUs),
          audioCapacity_(audioCapacity == 0 ? 1 : audioCapacity),
          controlCapacity_(controlCapacity == 0 ? 1 : controlCapacity) {}

    PrioritySendScheduler(const PrioritySendScheduler&) = delete;
    PrioritySendScheduler& operator=(const PrioritySendScheduler&) = delete;

    bool OfferControl(MessageType type, std::vector<std::uint8_t> payload, std::int64_t nowUs) {
        {
            std::lock_guard lock(mutex_);
            if (closed_) return false;
            if (control_.size() >= controlCapacity_) {
                control_.pop_front();
                ++controlDropped_;
            }
            control_.push_back(PriorityControlItem{type, std::move(payload), nowUs});
        }
        cv_.notify_one();
        return true;
    }

    bool OfferAudio(AudioT audio) {
        {
            std::lock_guard lock(mutex_);
            if (closed_) return false;
            if (audio_.size() >= audioCapacity_) {
                audio_.pop_front();
                ++audioDropped_;
            }
            audio_.push_back(std::move(audio));
        }
        cv_.notify_one();
        return true;
    }

    VideoQueueOfferResult OfferVideo(VideoT video, bool keyframe, std::int64_t nowUs) {
        auto res = videoQueue_.Offer(std::move(video), keyframe, nowUs);
        if (res.admitted) cv_.notify_one();
        return res;
    }

    // Drains strictly in priority order: Control -> Audio -> Video.
    template <class Rep, class Period>
    std::optional<PoppedItem> PopNext(std::stop_token stop, std::chrono::duration<Rep, Period> timeout,
                                      std::int64_t (*nowFn)(), VideoQueuePopResult& staleOnlyMeta) {
        staleOnlyMeta = {};
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, stop, timeout, [&] {
            return !control_.empty() || !audio_.empty() || videoQueue_.Stats(nowFn()).depth > 0 || closed_;
        });
        return TryPopNextLocked(nowFn(), staleOnlyMeta);
    }

    std::optional<PoppedItem> TryPopNext(std::int64_t nowUs, VideoQueuePopResult& staleOnlyMeta) {
        staleOnlyMeta = {};
        std::lock_guard lock(mutex_);
        return TryPopNextLocked(nowUs, staleOnlyMeta);
    }

    void SetVideoCapacity(std::size_t frames) { videoQueue_.SetCapacity(frames); }  // R8.1
    void MarkVideoBroken(bool clearQueued = false) { videoQueue_.MarkBroken(clearQueued); }

    void ResetSession() {
        std::lock_guard lock(mutex_);
        control_.clear();
        audio_.clear();
        controlDropped_ = 0;
        audioDropped_ = 0;
        closed_ = false;
        videoQueue_.ResetSession();
    }

    void ClearAll() {
        std::lock_guard lock(mutex_);
        control_.clear();
        audio_.clear();
        videoQueue_.Clear();
    }

    void Close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        videoQueue_.Close();
        cv_.notify_all();
    }

    [[nodiscard]] VideoQueueStats VideoStats(std::int64_t nowUs) const { return videoQueue_.Stats(nowUs); }
    [[nodiscard]] std::uint64_t AudioDropped() const {
        std::lock_guard lock(mutex_);
        return audioDropped_;
    }
    [[nodiscard]] std::uint64_t ControlDropped() const {
        std::lock_guard lock(mutex_);
        return controlDropped_;
    }

private:
    std::optional<PoppedItem> TryPopNextLocked(std::int64_t nowUs, VideoQueuePopResult& staleOnlyMeta) {
        if (!control_.empty()) {
            PoppedItem out;
            out.priority = SendPriority::Control;
            out.control = std::move(control_.front());
            control_.pop_front();
            return out;
        }
        if (!audio_.empty()) {
            PoppedItem out;
            out.priority = SendPriority::Audio;
            out.audio = std::move(audio_.front());
            audio_.pop_front();
            return out;
        }
        VideoQueuePopResult meta;
        if (auto v = videoQueue_.TryPopFresh(nowUs, meta)) {
            PoppedItem out;
            out.priority = SendPriority::Video;
            out.video = std::move(*v);
            out.videoMeta = meta;
            return out;
        }
        staleOnlyMeta = meta;
        return std::nullopt;
    }

    CodecAwareVideoQueue<VideoT> videoQueue_;
    const std::size_t audioCapacity_;
    const std::size_t controlCapacity_;
    mutable std::mutex mutex_;
    std::condition_variable_any cv_;
    std::deque<PriorityControlItem> control_;
    std::deque<AudioT> audio_;
    std::uint64_t controlDropped_ = 0;
    std::uint64_t audioDropped_ = 0;
    bool closed_ = false;
};

}  // namespace orbit::net
