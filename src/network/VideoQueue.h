#pragma once

// R5.1 Bounded, codec-aware video frame queue with keyframe recovery and
// stale-frame eviction.
//
// Invariants:
// - Never exceeds `capacity` queued frames.
// - Never blindly drops an individual P-frame while leaving dependent later
//   P-frames in the queue; any P-frame drop marks the H.264 dependency chain
//   broken until a fresh IDR keyframe arrives.
// - A fresh IDR keyframe arriving when the queue is full or stale evicts older
//   queued frames and is admitted immediately (zero wasted IDRs).
// - Keyframe requests are rate-limited by a bounded cooldown to avoid IDR
//   storms under sustained TCP congestion.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>

#include "network/KeyframeGate.h"

namespace orbit::net {

struct VideoQueueOfferResult {
    bool admitted = false;
    bool requestKeyframe = false;
    std::size_t droppedQueueFull = 0;
    std::size_t droppedSupersededByKeyframe = 0;
    std::size_t discardedAwaitKey = 0;
};

struct VideoQueuePopResult {
    bool requestKeyframe = false;
    std::size_t droppedStale = 0;
    std::int64_t queueWaitUs = 0;
};

struct VideoQueueStats {
    std::size_t depth = 0;
    double oldestAgeMs = 0.0;
    std::uint64_t droppedQueueFull = 0;
    std::uint64_t droppedStale = 0;
    std::uint64_t discardedAwaitKey = 0;
    std::uint64_t idrSupersededCount = 0;
    std::uint64_t keyframeRequestsSuppressed = 0;
    bool gateBroken = false;
};

template <class T>
class CodecAwareVideoQueue {
public:
    struct Entry {
        T payload;
        bool keyframe = false;
        std::int64_t enqueuedUs = 0;
    };

    explicit CodecAwareVideoQueue(std::size_t capacity = 3, std::int64_t maxAgeUs = 120'000,
                                  std::int64_t keyframeRequestCooldownUs = 300'000) noexcept
        : capacity_(capacity == 0 ? 1 : capacity),
          maxAgeUs_(std::max<std::int64_t>(0, maxAgeUs)),
          keyframeCooldownUs_(std::max<std::int64_t>(0, keyframeRequestCooldownUs)) {}

    CodecAwareVideoQueue(const CodecAwareVideoQueue&) = delete;
    CodecAwareVideoQueue& operator=(const CodecAwareVideoQueue&) = delete;

    VideoQueueOfferResult Offer(T payload, bool keyframe, std::int64_t nowUs) {
        VideoQueueOfferResult out;
        {
            std::lock_guard lock(mutex_);
            if (closed_) return out;

            if (keyframe) {
                // Fresh IDR restores decoder sync unconditionally. If the queue is
                // full or holds stale frames, evict them and admit the fresh IDR
                // immediately instead of dropping the IDR and requesting another.
                const bool staleFront =
                    maxAgeUs_ > 0 && !items_.empty() && (nowUs - items_.front().enqueuedUs) > maxAgeUs_;
                if (items_.size() >= capacity_ || staleFront) {
                    const std::size_t evicted = items_.size();
                    items_.clear();
                    out.droppedSupersededByKeyframe = evicted;
                    idrSupersededCount_ += evicted;
                }
                (void)gate_.Admit(true);
                items_.push_back(Entry{std::move(payload), true, nowUs});
                out.admitted = true;
            } else {
                if (!gate_.Admit(false)) {
                    out.discardedAwaitKey = 1;
                    out.requestKeyframe = ShouldRequestKeyframeLocked(nowUs);
                    return out;
                }
                if (items_.size() >= capacity_) {
                    // Queue is full and incoming frame is a dependent P-frame:
                    // drop the stale queued chain and wait for a fresh IDR.
                    const std::size_t dropped = items_.size() + 1;
                    items_.clear();
                    gate_.MarkBroken();
                    droppedQueueFull_ += 1;  // count overflow event consistently with prior metrics
                    out.droppedQueueFull = dropped;
                    out.requestKeyframe = ShouldRequestKeyframeLocked(nowUs);
                    return out;
                }
                items_.push_back(Entry{std::move(payload), false, nowUs});
                out.admitted = true;
            }
        }
        cv_.notify_one();
        return out;
    }

    // Pops the next fresh frame. If the front frame is older than maxAgeUs_:
    // - If a fresher keyframe is already queued behind it, drops stale frames
    //   up to that keyframe and returns the keyframe directly.
    // - Otherwise clears the stale P-frame chain, marks the gate broken, and
    //   signals a keyframe request (rate-limited by cooldown).
    template <class Rep, class Period>
    std::optional<Entry> PopFresh(std::stop_token stop, std::chrono::duration<Rep, Period> timeout,
                                  std::int64_t (*nowFn)(), VideoQueuePopResult& meta) {
        meta = {};
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, stop, timeout, [&] { return !items_.empty() || closed_; });
        return PopFreshLocked(nowFn(), meta);
    }

    // Non-blocking variant for deterministic unit tests and polling loops.
    std::optional<Entry> TryPopFresh(std::int64_t nowUs, VideoQueuePopResult& meta) {
        meta = {};
        std::lock_guard lock(mutex_);
        return PopFreshLocked(nowUs, meta);
    }

    // R8.1: the queue holds a span of time, not a number of frames (3 at 60 fps, 6 at 120: 50 ms either way).
    void SetCapacity(std::size_t capacity) {
        std::lock_guard lock(mutex_);
        capacity_ = capacity == 0 ? 1 : capacity;
    }

    void MarkBroken(bool clearQueued = false) {
        std::lock_guard lock(mutex_);
        if (clearQueued) items_.clear();
        gate_.MarkBroken();
    }

    void ResetSession() {
        std::lock_guard lock(mutex_);
        items_.clear();
        gate_ = {};
        droppedQueueFull_ = 0;
        droppedStale_ = 0;
        idrSupersededCount_ = 0;
        keyframeRequestsSuppressed_ = 0;
        lastKeyframeRequestUs_ = 0;
        closed_ = false;
    }

    void Clear() {
        std::lock_guard lock(mutex_);
        items_.clear();
    }

    void Close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    [[nodiscard]] VideoQueueStats Stats(std::int64_t nowUs) const {
        std::lock_guard lock(mutex_);
        VideoQueueStats s;
        s.depth = items_.size();
        if (!items_.empty() && nowUs > items_.front().enqueuedUs) {
            s.oldestAgeMs = static_cast<double>(nowUs - items_.front().enqueuedUs) / 1000.0;
        }
        s.droppedQueueFull = droppedQueueFull_;
        s.droppedStale = droppedStale_;
        s.discardedAwaitKey = gate_.Discarded();
        s.idrSupersededCount = idrSupersededCount_;
        s.keyframeRequestsSuppressed = keyframeRequestsSuppressed_;
        s.gateBroken = gate_.Broken();
        return s;
    }

private:
    bool ShouldRequestKeyframeLocked(std::int64_t nowUs) noexcept {
        if (keyframeCooldownUs_ > 0 && lastKeyframeRequestUs_ != 0 &&
            (nowUs - lastKeyframeRequestUs_) < keyframeCooldownUs_) {
            ++keyframeRequestsSuppressed_;
            return false;
        }
        lastKeyframeRequestUs_ = nowUs;
        return true;
    }

    std::optional<Entry> PopFreshLocked(std::int64_t nowUs, VideoQueuePopResult& meta) {
        while (!items_.empty()) {
            const auto& front = items_.front();
            const std::int64_t ageUs = nowUs > front.enqueuedUs ? (nowUs - front.enqueuedUs) : 0;
            if (maxAgeUs_ > 0 && ageUs > maxAgeUs_) {
                // Check if a fresher keyframe is already queued behind this stale frame.
                auto it = items_.begin();
                ++it;
                while (it != items_.end() && !it->keyframe) ++it;
                if (it != items_.end()) {
                    const std::size_t dropped = static_cast<std::size_t>(it - items_.begin());
                    items_.erase(items_.begin(), it);
                    droppedStale_ += dropped;
                    meta.droppedStale += dropped;
                    continue;  // evaluate the queued keyframe
                }
                // No queued keyframe behind it. If the front itself is a keyframe and it's
                // the only recovery point, still deliver it unless it's absurdly old (> 4x).
                if (front.keyframe && ageUs <= maxAgeUs_ * 4) {
                    Entry e = std::move(items_.front());
                    items_.pop_front();
                    meta.queueWaitUs = ageUs;
                    return e;
                }
                // All remaining queued frames are stale dependent P-frames (or ancient IDR):
                // drop the entire chain safely and request a fresh keyframe.
                const std::size_t dropped = items_.size();
                items_.clear();
                gate_.MarkBroken();
                droppedStale_ += dropped;
                meta.droppedStale += dropped;
                meta.requestKeyframe = ShouldRequestKeyframeLocked(nowUs);
                return std::nullopt;
            }
            Entry e = std::move(items_.front());
            items_.pop_front();
            meta.queueWaitUs = ageUs;
            return e;
        }
        return std::nullopt;
    }

    std::size_t capacity_;
    const std::int64_t maxAgeUs_;
    const std::int64_t keyframeCooldownUs_;
    mutable std::mutex mutex_;
    std::condition_variable_any cv_;
    std::deque<Entry> items_;
    KeyframeGate gate_;
    std::uint64_t droppedQueueFull_ = 0;
    std::uint64_t droppedStale_ = 0;
    std::uint64_t idrSupersededCount_ = 0;
    std::uint64_t keyframeRequestsSuppressed_ = 0;
    std::int64_t lastKeyframeRequestUs_ = 0;
    bool closed_ = false;
};

}  // namespace orbit::net
