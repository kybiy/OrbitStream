#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include "core/BoundedQueue.h"

using namespace orbit;
using namespace std::chrono_literals;

TEST(BoundedQueue, NeverExceedsCapacityAndDropsOldest) {
    BoundedQueue<int> q(3, OverflowPolicy::DropOldest);
    for (int i = 0; i < 10; ++i) q.Push(i);
    EXPECT_EQ(q.Size(), 3u);
    EXPECT_EQ(q.DroppedCount(), 7u);
    EXPECT_EQ(*q.TryPop(), 7);
    EXPECT_EQ(*q.TryPop(), 8);
    EXPECT_EQ(*q.TryPop(), 9);
    EXPECT_FALSE(q.TryPop().has_value());
}

TEST(BoundedQueue, RejectPolicyKeepsExistingItems) {
    BoundedQueue<int> q(2, OverflowPolicy::Reject);
    EXPECT_EQ(q.Push(1), PushResult::Pushed);
    EXPECT_EQ(q.Push(2), PushResult::Pushed);
    EXPECT_EQ(q.Push(3), PushResult::Rejected);
    EXPECT_EQ(*q.TryPop(), 1);
    EXPECT_EQ(q.DroppedCount(), 1u);
}

TEST(BoundedQueue, ZeroCapacityIsClampedToOne) {
    BoundedQueue<int> q(0);
    EXPECT_EQ(q.Capacity(), 1u);
}

TEST(BoundedQueue, PopTimesOut) {
    BoundedQueue<int> q(1);
    std::stop_source stop;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(q.Pop(stop.get_token(), 30ms).has_value());
    EXPECT_GE(std::chrono::steady_clock::now() - start, 25ms);
}

TEST(BoundedQueue, CloseWakesBlockedConsumerAndRejectsPush) {
    BoundedQueue<int> q(4);
    std::atomic<bool> returned{false};
    std::jthread consumer([&](std::stop_token st) {
        auto v = q.Pop(st, 10s);
        EXPECT_FALSE(v.has_value());
        returned = true;
    });
    std::this_thread::sleep_for(20ms);
    q.Close();
    consumer.join();
    EXPECT_TRUE(returned);
    EXPECT_EQ(q.Push(1), PushResult::Closed);
}

TEST(BoundedQueue, StopTokenCancelsBlockedPop) {
    BoundedQueue<int> q(4);
    const auto start = std::chrono::steady_clock::now();
    {
        std::jthread consumer([&](std::stop_token st) { EXPECT_FALSE(q.Pop(st, 10s).has_value()); });
        std::this_thread::sleep_for(20ms);
        // jthread destructor requests stop and joins: must not wait 10 s.
    }
    EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
}

TEST(BoundedQueue, ConcurrentProducersConsumersDeliverEverythingWithReject) {
    constexpr int kProducers = 4, kPerProducer = 5000;
    BoundedQueue<int> q(64, OverflowPolicy::Reject);
    std::atomic<int> consumed{0}, rejected{0};
    {
        std::vector<std::jthread> consumers;
        for (int c = 0; c < 2; ++c) {
            consumers.emplace_back([&](std::stop_token st) {
                while (true) {
                    auto v = q.Pop(st, 50ms);
                    if (v) ++consumed;
                    else if (q.IsClosed()) break;
                }
            });
        }
        {
            std::vector<std::jthread> producers;
            for (int p = 0; p < kProducers; ++p) {
                producers.emplace_back([&] {
                    for (int i = 0; i < kPerProducer; ++i) {
                        while (q.Push(i) == PushResult::Rejected) {
                            ++rejected;
                            std::this_thread::yield();
                        }
                    }
                });
            }
        }
        while (q.Size() > 0) std::this_thread::sleep_for(1ms);
        q.Close();
    }
    EXPECT_EQ(consumed.load(), kProducers * kPerProducer);
}

TEST(BoundedQueue, OwnedResourcesAreReleasedOnDropAndClear) {
    auto tracker = std::make_shared<int>(0);
    {
        BoundedQueue<std::shared_ptr<int>> q(2);
        for (int i = 0; i < 5; ++i) q.Push(tracker);
        EXPECT_EQ(tracker.use_count(), 3);  // 2 queued + local
        EXPECT_EQ(q.Clear(), 2u);
        EXPECT_EQ(tracker.use_count(), 1);
        q.Push(tracker);
    }
    EXPECT_EQ(tracker.use_count(), 1);  // destructor released remaining item
}
