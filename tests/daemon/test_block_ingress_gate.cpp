#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "daemon/services/block_ingress_gate.h"

TEST(BlockIngressGate, ConcurrentDuplicateHasSingleOwner)
{
    dinero::BlockIngressGate gate;
    const std::vector<uint8_t> payload{0x01, 0x00, 0x02, 0xff};
    std::mutex mutex;
    std::condition_variable cv;
    bool owner_entered = false;
    bool release_owner = false;

    std::thread owner([&] {
        auto lease = gate.try_enter(payload);
        ASSERT_TRUE(lease.has_value());
        {
            std::lock_guard<std::mutex> lock(mutex);
            owner_entered = true;
        }
        cv.notify_all();
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [&] { return release_owner; });
    });

    {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [&] { return owner_entered; });
    }

    constexpr int kDuplicates = 32;
    std::atomic<int> admitted{0};
    std::vector<std::thread> duplicates;
    for (int i = 0; i < kDuplicates; ++i) {
        duplicates.emplace_back([&] {
            if (gate.try_enter(payload)) ++admitted;
        });
    }
    for (auto& thread : duplicates) thread.join();

    EXPECT_EQ(admitted.load(), 0);
    EXPECT_EQ(gate.active(), 1u);
    {
        std::lock_guard<std::mutex> lock(mutex);
        release_owner = true;
    }
    cv.notify_all();
    owner.join();
    EXPECT_EQ(gate.active(), 0u);
}

TEST(BlockIngressGate, LeaseReleaseAllowsRetry)
{
    dinero::BlockIngressGate gate;
    const std::vector<uint8_t> payload{0x10, 0x20};
    {
        auto first = gate.try_enter(payload);
        ASSERT_TRUE(first.has_value());
        EXPECT_FALSE(gate.try_enter(payload).has_value());
    }
    EXPECT_TRUE(gate.try_enter(payload).has_value());
}

TEST(BlockIngressGate, DifferentPayloadsRemainParallel)
{
    dinero::BlockIngressGate gate;
    auto first = gate.try_enter({0x01});
    auto second = gate.try_enter({0x02});
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(gate.active(), 2u);
}

TEST(BlockIngressGate, EmptyMalformedPayloadIsSafelyDeduplicated)
{
    dinero::BlockIngressGate gate;
    auto first = gate.try_enter({});
    ASSERT_TRUE(first.has_value());
    EXPECT_FALSE(gate.try_enter({}).has_value());
}

int main(int argc, char** argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
