#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <stop_token>

namespace orbit {

// What to do when a producer pushes into a full queue.
enum class OverflowPolicy {
    DropOldest,  // real-time media: newest data wins, latency stays bounded
    Reject,      // caller decides (e.g. count a drop, request a keyframe)
};

enum class PushResult { Pushed, DroppedOldest, Rejected, Closed };

// Fixed-capacity MPMC queue. Never grows beyond `capacity`, so a slow consumer
// cannot cause unbounded memory growth or ever-increasing latency.
template <class T>
class BoundedQueue {
public:
    explicit BoundedQueue(std::size_t capacity, OverflowPolicy policy = OverflowPolicy::DropOldest)
        : capacity_(capacity == 0 ? 1 : capacity), policy_(policy) {}

    BoundedQueue(const BoundedQueue&) = delete;
    BoundedQueue& operator=(const BoundedQueue&) = delete;

    PushResult Push(T value) {
        PushResult result = PushResult::Pushed;
        {
            std::lock_guard lock(mutex_);
            if (closed_) return PushResult::Closed;
            if (items_.size() >= capacity_) {
                if (policy_ == OverflowPolicy::Reject) {
                    ++dropped_;
                    return PushResult::Rejected;
                }
                items_.pop_front();
                ++dropped_;
                result = PushResult::DroppedOldest;
            }
            items_.push_back(std::move(value));
        }
        cv_.notify_one();
        return result;
    }

    // Blocks until an item is available, the queue is closed, the stop token
    // is triggered or the timeout expires.
    template <class Rep, class Period>
    std::optional<T> Pop(std::stop_token stop, std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, stop, timeout, [&] { return !items_.empty() || closed_; });
        if (items_.empty()) return std::nullopt;
        T value = std::move(items_.front());
        items_.pop_front();
        return value;
    }

    std::optional<T> TryPop() {
        std::lock_guard lock(mutex_);
        if (items_.empty()) return std::nullopt;
        T value = std::move(items_.front());
        items_.pop_front();
        return value;
    }

    // Removes every queued item; returns how many were discarded.
    std::size_t Clear() {
        std::lock_guard lock(mutex_);
        const std::size_t n = items_.size();
        items_.clear();
        return n;
    }

    [[nodiscard]] std::optional<T> Front() const {
        std::lock_guard lock(mutex_);
        if (items_.empty()) return std::nullopt;
        return items_.front();
    }

    void Close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    [[nodiscard]] bool IsClosed() const {
        std::lock_guard lock(mutex_);
        return closed_;
    }
    [[nodiscard]] std::size_t Size() const {
        std::lock_guard lock(mutex_);
        return items_.size();
    }
    [[nodiscard]] std::size_t Capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::size_t DroppedCount() const {
        std::lock_guard lock(mutex_);
        return dropped_;
    }

private:
    const std::size_t capacity_;
    const OverflowPolicy policy_;
    mutable std::mutex mutex_;
    std::condition_variable_any cv_;
    std::deque<T> items_;
    std::size_t dropped_ = 0;
    bool closed_ = false;
};

}  // namespace orbit
