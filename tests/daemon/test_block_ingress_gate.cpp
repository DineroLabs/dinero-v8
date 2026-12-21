#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "daemon/services/block_ingress_gate.h"
#include "consensus/header_consensus.h"

TEST(BlockIngressGate, ConcurrentDuplicateHasSingleOwner)
{
    dinero::BlockIngressGate gate;
    const std::vector<uint8_t> payload(437, 0);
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

TEST(BlockIngressGate, UsesTheWholeHeaderAndOnlyTheHeader)
{
    dinero::BlockIngressGate gate;
    constexpr auto header = dinero::consensus::HEADER_SIZE;
    std::vector<uint8_t> block(header + 1, 0);
    auto first = gate.try_enter(block);
    ASSERT_TRUE(first);
    block[header] = 1;
    EXPECT_FALSE(gate.try_enter(block));
    block[header - 1] = 1;
    EXPECT_TRUE(gate.try_enter(block));
    EXPECT_EQ(gate.active(), 1u);
}

TEST(BlockIngressGate, UnwindingReleasesOnlyTheAffectedHeader)
{
    dinero::BlockIngressGate gate;
    std::vector<uint8_t> first(437, 0), second(437, 1);
    auto held = gate.try_enter(first);
    ASSERT_TRUE(held);
    EXPECT_THROW({
        auto other = gate.try_enter(second);
        EXPECT_TRUE(other);
        throw std::runtime_error("callback stopped");
    }, std::runtime_error);
    EXPECT_FALSE(gate.try_enter(first));
    EXPECT_TRUE(gate.try_enter(second));
    EXPECT_EQ(gate.active(), 1u);
}

int main(int argc, char** argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
