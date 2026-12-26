// The headers receive limit counts messages nobody asked for, not replies to
// our own getheaders (2026-12-26). gtest EXPECT/ASSERT only.

#include <gtest/gtest.h>

#include "daemon/services/headers_receive_limit.h"

namespace {

using dinero::daemon::admitHeadersMessage;
using dinero::daemon::HeadersReceiveState;
using dinero::daemon::kMaxHeaderRepliesOwed;
using dinero::daemon::noteHeadersRequested;

constexpr uint32_t kLimit = 32;  // P2PService::MAX_HEADERS_PER_SECOND
constexpr int64_t kNow = 5'000'000;

// The failure from the field: a nearby peer answers faster than the limit.
TEST(HeadersReceiveLimit, RepliesToOurRequestsAreNeverDropped) {
    HeadersReceiveState state;
    for (int round_trip = 0; round_trip < 200; ++round_trip) {
        noteHeadersRequested(state);
        ASSERT_TRUE(admitHeadersMessage(kNow + round_trip, kLimit, state))
            << "reply " << round_trip + 1 << " within one second was dropped";
    }
    EXPECT_EQ(state.replies_owed, 0U);
    EXPECT_EQ(state.counted, 0U) << "replies must not use up the limit";
}

TEST(HeadersReceiveLimit, UnrequestedMessagesKeepTheLimit) {
    HeadersReceiveState state;
    for (uint32_t i = 0; i < kLimit; ++i) EXPECT_TRUE(admitHeadersMessage(kNow, kLimit, state));
    EXPECT_FALSE(admitHeadersMessage(kNow, kLimit, state));
    EXPECT_FALSE(admitHeadersMessage(kNow + 1000, kLimit, state));
    EXPECT_TRUE(admitHeadersMessage(kNow + 1001, kLimit, state)) << "a new second starts a new count";
}

// One request buys one message, not an open door.
TEST(HeadersReceiveLimit, FloodAfterOneRequestIsStillLimited) {
    HeadersReceiveState state;
    noteHeadersRequested(state);
    int admitted = 0;
    for (int i = 0; i < 500; ++i) admitted += admitHeadersMessage(kNow, kLimit, state);
    EXPECT_EQ(admitted, 1 + static_cast<int>(kLimit));
}

// Requests to a silent peer do not add up to a large free allowance.
TEST(HeadersReceiveLimit, UnansweredRequestsAreBounded) {
    HeadersReceiveState state;
    for (int i = 0; i < 1000; ++i) noteHeadersRequested(state);
    int admitted = 0;
    for (int i = 0; i < 500; ++i) admitted += admitHeadersMessage(kNow, kLimit, state);
    EXPECT_EQ(admitted, static_cast<int>(kMaxHeaderRepliesOwed + kLimit));
}

// A reply that arrives after the limit was reached is still let through.
TEST(HeadersReceiveLimit, ReplyIsAdmittedAfterTheLimitWasReached) {
    HeadersReceiveState state;
    for (uint32_t i = 0; i <= kLimit; ++i) admitHeadersMessage(kNow, kLimit, state);
    ASSERT_FALSE(admitHeadersMessage(kNow, kLimit, state));
    noteHeadersRequested(state);
    EXPECT_TRUE(admitHeadersMessage(kNow, kLimit, state));
    EXPECT_FALSE(admitHeadersMessage(kNow, kLimit, state));
}

}  // namespace
