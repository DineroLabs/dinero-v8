#include "daemon/services/p2p_service.h"
#include "common/test_logger.h"
#include "consensus/chainparams.h"
#include "consensus/header_chain.h"
#include "consensus/header_consensus.h"
#include "consensus/header_sync_p2p.h"
#include "daemon/daemon_context.h"
#include "daemon/header_peer_id.h"
#include "mining/block_assembler.h"

#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <chrono>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace dinero {

struct P2PServiceRateTestAccess {
    static void InstallLogger(P2PService& service, ILogger& logger) {
        service.logger_interface_ = &logger;
    }
    static void Receive(P2PService& service, const std::string& peer,
                        const ::P2PMessage& message) {
        service.HandleP2PMessage(peer, message);
    }
    static uint64_t HeaderEvents(const P2PService& service) {
        return service.peer_header_events_.load();
    }
    static bool Tx(P2PService& service, const std::string& peer) {
        return service.checkTxRate(peer);
    }
    static bool Headers(P2PService& service, const std::string& peer) {
        return service.checkHeadersRate(peer);
    }
    static void Expire(P2PService& service, const std::string& peer) {
        // No workers are running when the test advances these windows.
        service.tx_rate_tracker_.at(peer).window_start = 0;
        service.headers_rate_tracker_.at(peer).window_start = 0;
    }
    static auto Sizes(const P2PService& service) {
        // Only called after all worker threads have joined.
        return std::pair(service.tx_rate_tracker_.size(),
                         service.headers_rate_tracker_.size());
    }
};

// Exercise the real dispatch boundary without starting any sockets. A blocked
// callback makes the order deterministic without relying on scheduler timing.
TEST(P2PServiceBlockIngress, ConcurrentDeliveryAndRetry) {
    using namespace std::chrono_literals;
    using Access = P2PServiceRateTestAccess;
    NullLogger logger;
    P2PService service;
    Access::InstallLogger(service, logger);
    ::P2PMessage block{};
    block.command = "block";
    block.payload.resize(437);
    auto other = block;
    other.payload[consensus::HEADER_SIZE - 1] = 1;
    std::promise<void> entered, resume;
    auto active = entered.get_future();
    auto wait = resume.get_future();
    std::atomic<unsigned> calls{0};
    service.OnNewBlock = [&](const std::string& peer, const ::P2PMessage&) {
        ++calls;
        if (peer == "first") {
            entered.set_value();
            EXPECT_EQ(wait.wait_for(5s), std::future_status::ready);
        }
    };
    auto first = std::async(std::launch::async, [&] {
        Access::Receive(service, "first", block);
    });
    ASSERT_EQ(active.wait_for(5s), std::future_status::ready);
    Access::Receive(service, "second", block);
    EXPECT_EQ(calls.load(), 1u);
    Access::Receive(service, "second", other);
    EXPECT_EQ(calls.load(), 2u);
    resume.set_value();
    first.get();
    Access::Receive(service, "second", block);
    EXPECT_EQ(calls.load(), 3u);
    EXPECT_EQ(Access::HeaderEvents(service), 4u);
}

TEST(P2PServiceBlockIngress, CallbackExceptionAllowsRetry) {
    using Access = P2PServiceRateTestAccess;
    NullLogger logger;
    P2PService service;
    Access::InstallLogger(service, logger);
    ::P2PMessage block{};
    block.command = "block";
    block.payload.resize(437);
    unsigned calls = 0;
    service.OnNewBlock = [&](const std::string&, const ::P2PMessage&) {
        if (++calls == 1) throw std::runtime_error("callback stopped");
    };
    EXPECT_THROW(Access::Receive(service, "first", block), std::runtime_error);
    Access::Receive(service, "second", block);
    EXPECT_EQ(calls, 2u);
}

// The height of an announced block is only a guess until its header arrives.
struct AnnouncementFixture : ::testing::Test {
    NullLogger logger;
    P2PService service;
    DaemonContext context;
    std::vector<BlockHeader> reply;
    unsigned asked = 0;

    static BlockHeader Child(const uint256& parent, uint32_t time) {
        BlockHeader header{};
        header.version = 1;
        header.prev_block_hash = parent;
        header.merkle_root = uint256();
        header.timestamp = time;
        header.difficulty = 0x1d00ffff;
        header.nonce = 1;
        header.utreexo_root = uint256();
        return header;
    }
    // Of two headers with the same work the one with the smaller hash is best.
    static BlockHeader Beside(const BlockHeader& ours, bool best) {
        auto header = Child(ours.prev_block_hash, 1000002);
        while ((header.GetHash() < ours.GetHash()) != best) ++header.nonce;
        return header;
    }
    void SetUp() override {
        SelectParams(Chain::REGTEST);
        P2PServiceRateTestAccess::InstallLogger(service, logger);
        context.header_chain = std::make_shared<consensus::HeaderChainSelector>();
        context.header_sync = std::make_shared<consensus::HeaderSyncP2P>(context.header_chain.get());
        context.header_sync->SetSendGetheadersCallback(
            [this](uint64_t, const auto&, const uint256&) { ++asked; return true; });
        DaemonContext::setInstance(&context);
        for (const char* peer : {"a", "b"})
            context.header_sync->OnPeerConnected(daemon::HeaderPeerId(peer), 0, uint256{}, true);
        service.OnHeaders = [this](const std::string& peer, const ::P2PMessage&) {
            context.header_sync->ProcessHeaders(daemon::HeaderPeerId(peer), reply);
        };
    }
    void TearDown() override { DaemonContext::setInstance(nullptr); }
    bool Ask(const std::string& peer) {
        return context.header_sync->RequestHeadersFromPeer(
            daemon::HeaderPeerId(peer), consensus::HeaderRequestMode::REFRESH);
    }
    void Answer(const std::string& peer, std::vector<BlockHeader> headers) {
        reply = std::move(headers);
        ::P2PMessage message{};
        message.command = "headers";
        P2PServiceRateTestAccess::Receive(service, peer, message);
    }
    uint32_t HeightOf(const std::string& peer) {
        return context.header_sync->GetSyncManager()->PeerBestHeight(daemon::HeaderPeerId(peer));
    }
};

TEST_F(AnnouncementFixture, PeerWithABlockBesideOursIsAskedAgain) {
    const auto genesis = Child(uint256{}, 1000000);
    const auto ours = Child(genesis.GetHash(), 1000001), beside = Beside(ours, false);
    ASSERT_TRUE(context.header_chain->AddHeader(genesis));
    ASSERT_TRUE(context.header_chain->AddHeader(ours));

    service.NoteBlockAnnouncement("a", beside.GetHash());
    ASSERT_TRUE(Ask("a"));
    Answer("a", {beside});
    EXPECT_EQ(HeightOf("a"), 1u);
    Answer("a", {});  // the end of its chain, when it was asked for more

    const auto next = Child(beside.GetHash(), 1000003);
    service.NoteBlockAnnouncement("a", next.GetHash());
    ASSERT_TRUE(Ask("a")) << "an honest peer must not wait out a penalty";
    Answer("a", {next});
    EXPECT_EQ(HeightOf("a"), 2u);
}

// Two peers announce the same block; the second one answers with what the
// first one already sent.
TEST_F(AnnouncementFixture, SecondPeerWithTheSameBlockIsAskedAgain) {
    const auto genesis = Child(uint256{}, 1000000);
    const auto ours = Child(genesis.GetHash(), 1000001), beside = Beside(ours, false);
    ASSERT_TRUE(context.header_chain->AddHeader(genesis));
    ASSERT_TRUE(context.header_chain->AddHeader(ours));

    for (const char* peer : {"a", "b"}) service.NoteBlockAnnouncement(peer, beside.GetHash());
    ASSERT_TRUE(Ask("a"));
    Answer("a", {beside});
    Answer("a", {});
    ASSERT_TRUE(Ask("b"));
    Answer("b", {beside});
    EXPECT_TRUE(Ask("b")) << "an honest peer must not wait out a penalty";

    // The header can also come in another way, for example with a block.
    const auto third = Child(genesis.GetHash(), 1000003);
    service.NoteBlockAnnouncement("b", third.GetHash());
    ASSERT_TRUE(context.header_chain->AddHeader(third));
    Answer("b", {third});
    EXPECT_TRUE(Ask("b")) << "an honest peer must not wait out a penalty";
}

// The same when that block is the better one of the two: the question names it
// then, and the second peer has nothing to add.
TEST_F(AnnouncementFixture, SecondPeerWithTheNewBestBlockIsAskedAgain) {
    const auto genesis = Child(uint256{}, 1000000);
    const auto ours = Child(genesis.GetHash(), 1000001), beside = Beside(ours, true);
    ASSERT_TRUE(context.header_chain->AddHeader(genesis));
    ASSERT_TRUE(context.header_chain->AddHeader(ours));

    for (const char* peer : {"a", "b"}) service.NoteBlockAnnouncement(peer, beside.GetHash());
    ASSERT_TRUE(Ask("a"));
    Answer("a", {beside});
    Answer("a", {});
    ASSERT_TRUE(Ask("b"));
    Answer("b", {});
    EXPECT_EQ(HeightOf("b"), 1u);
    EXPECT_TRUE(Ask("b")) << "an honest peer must not wait out a penalty";
}

// A peer that never shows the block it announced keeps its short penalty, and
// the height another message proved is not lowered.
TEST_F(AnnouncementFixture, UnprovenAnnouncementAndProvenHeightStay) {
    const auto genesis = Child(uint256{}, 1000000);
    const auto ours = Child(genesis.GetHash(), 1000001), beside = Beside(ours, false);
    ASSERT_TRUE(context.header_chain->AddHeader(genesis));
    ASSERT_TRUE(context.header_chain->AddHeader(ours));

    service.NoteBlockAnnouncement("a", Child(ours.GetHash(), 1000009).GetHash());
    ASSERT_TRUE(Ask("a"));
    Answer("a", {});
    EXPECT_FALSE(Ask("a"));

    service.NoteBlockAnnouncement("b", beside.GetHash());
    context.header_sync->GetSyncManager()->NotePeerHasHeader(
        daemon::HeaderPeerId("b"), 7, uint256{});
    ASSERT_TRUE(Ask("b"));
    Answer("b", {beside});
    EXPECT_EQ(HeightOf("b"), 7u);

    // The same when the height was proven before the announcement.
    const auto third = Child(genesis.GetHash(), 1000004);
    service.NoteBlockAnnouncement("b", third.GetHash());
    Answer("b", {third});
    EXPECT_EQ(HeightOf("b"), 7u);
}

TEST(P2PServiceRateLimits, IndependentPeerAndMessageBudgetsReset) {
    P2PService service;
    for (int i = 0; i < 10; ++i)
        EXPECT_TRUE(P2PServiceRateTestAccess::Tx(service, "a"));
    EXPECT_FALSE(P2PServiceRateTestAccess::Tx(service, "a"));
    for (int i = 0; i < 32; ++i)
        EXPECT_TRUE(P2PServiceRateTestAccess::Headers(service, "a"));
    EXPECT_FALSE(P2PServiceRateTestAccess::Headers(service, "a"));
    EXPECT_TRUE(P2PServiceRateTestAccess::Tx(service, "b"));
    EXPECT_TRUE(P2PServiceRateTestAccess::Headers(service, "b"));
    P2PServiceRateTestAccess::Expire(service, "a");
    EXPECT_TRUE(P2PServiceRateTestAccess::Tx(service, "a"));
    EXPECT_TRUE(P2PServiceRateTestAccess::Headers(service, "a"));
}

// The real dispatch: replies to getheaders we sent reach OnHeaders even when
// the peer answers faster than the limit. A fresh node lost its download peer
// to this limit after 32 batches (2026-12-26). Other messages stay limited.
TEST(P2PServiceRateLimits, RepliesToOurHeaderRequestsPassTheLimit) {
    using Access = P2PServiceRateTestAccess;
    NullLogger logger;
    P2PService service;
    Access::InstallLogger(service, logger);
    ::P2PMessage headers{};
    headers.command = "headers";
    unsigned delivered = 0;
    service.OnHeaders = [&](const std::string&, const ::P2PMessage&) { ++delivered; };

    for (int i = 0; i < 100; ++i) {
        service.NoteHeadersRequested("near");
        Access::Receive(service, "near", headers);
    }
    EXPECT_EQ(delivered, 100u);

    for (int i = 0; i < 100; ++i) Access::Receive(service, "near", headers);
    EXPECT_EQ(delivered, 132u) << "32 a second for messages nobody asked for";

    service.NoteHeadersRequested("other");
    Access::Receive(service, "near", headers);
    EXPECT_EQ(delivered, 132u) << "a request to one peer frees nothing for another";
}

TEST(P2PServiceRateLimits, ConcurrentMessagesShareOnePeerBudget) {
    P2PService service;
    std::barrier start(8);
    std::atomic<int> tx_accepted{0}, headers_accepted{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; ++t) {
        workers.emplace_back([&] {
            start.arrive_and_wait();
            for (int i = 0; i < 16; ++i) {
                tx_accepted += P2PServiceRateTestAccess::Tx(service, "shared");
                headers_accepted += P2PServiceRateTestAccess::Headers(service, "shared");
            }
        });
    }
    for (auto& worker : workers) worker.join();
    EXPECT_EQ(tx_accepted.load(), 10);
    EXPECT_EQ(headers_accepted.load(), 32);
}

TEST(P2PServiceRateLimits, ConcurrentPeerInsertionPreservesEveryEntry) {
    // Concurrent operator[]/rehash used to corrupt the map and orphan nodes.
    // Exercise the real service methods and destruction under ASan/LSan too.
    constexpr int kThreads = 8;
    constexpr int kPeersPerThread = 2000;
    P2PService service;
    std::barrier start(kThreads);
    std::atomic<int> accepted{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t] {
            start.arrive_and_wait();
            for (int i = 0; i < kPeersPerThread; ++i) {
                const auto peer = std::to_string(t) + ":" + std::to_string(i);
                accepted += P2PServiceRateTestAccess::Tx(service, peer);
                accepted += P2PServiceRateTestAccess::Headers(service, peer);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    EXPECT_EQ(accepted.load(), 2 * kThreads * kPeersPerThread);
    const auto [tx_peers, header_peers] = P2PServiceRateTestAccess::Sizes(service);
    EXPECT_EQ(tx_peers, kThreads * kPeersPerThread);
    EXPECT_EQ(header_peers, kThreads * kPeersPerThread);
}

}  // namespace dinero
