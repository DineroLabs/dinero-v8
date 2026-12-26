// A slow peer does not keep the header download (2026-12-26).
//
// The download stays with one peer: every reply asks the same peer for the
// next batch. A fresh v8.2.11 node ended up on a relayed link to a node that
// needed seconds for each batch, and stayed there while four direct peers,
// all ahead, were refused.
//
// These tests drive the real HeaderSyncP2P against several simulated peers
// with different reply times on a simulated clock. No sockets, no sleeps.
// gtest EXPECT/ASSERT only (scripts/ci/check_test_assertions.py).

#include "consensus/chainparams.h"
#include "consensus/header_chain.h"
#include "consensus/header_sync.h"
#include "consensus/header_sync_p2p.h"
#include "primitives/block.h"
#include "primitives/uint256.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

using namespace dinero;
using namespace dinero::consensus;

namespace {

constexpr size_t kBatch = 2000;  // HeaderSyncManager::MAX_HEADERS_PER_MSG

BlockHeader MakeHeader(const uint256& prev, uint32_t time) {
    BlockHeader h;
    h.version = 1;
    h.prev_block_hash = prev;
    h.merkle_root = uint256();
    h.timestamp = time;
    h.difficulty = 0x1d00ffff;
    h.nonce = 1;
    h.utreexo_root = uint256();
    return h;
}

std::vector<BlockHeader> MakeChain(size_t length) {
    uint256 none;
    none.SetNull();
    std::vector<BlockHeader> chain{MakeHeader(none, 1000000)};
    for (size_t i = 0; i < length; ++i) {
        chain.push_back(MakeHeader(chain.back().GetHash(), 2000000 + static_cast<uint32_t>(i)));
    }
    return chain;
}

struct Net {
    struct Peer {
        uint64_t reply_ms = 0;
        uint32_t claimed_height = 0;
        bool reachable = true;  // false: the request cannot be sent
        bool answers = true;    // false: the request is sent and never answered
        size_t asked = 0;
    };
    struct Reply {
        uint64_t peer;
        uint64_t at_ms;
        std::vector<BlockHeader> headers;
    };

    std::vector<BlockHeader> chain;  // every peer serves this chain
    std::map<std::string, size_t> height;
    HeaderChainSelector selector;
    HeaderSyncP2P sync{&selector};
    std::map<uint64_t, Peer> peers;
    std::deque<Reply> wire;
    uint64_t start_ms = 1'000'000;
    uint64_t now_ms = start_ms;
    size_t duplicates = 0;  // headers received that the node already had

    explicit Net(size_t batches) : chain(MakeChain(batches * kBatch)) {
        SelectParams(Chain::REGTEST);  // header validation consults Params()
        for (size_t h = 0; h < chain.size(); ++h) height[chain[h].GetHash().GetHex()] = h;
        EXPECT_TRUE(selector.AddHeader(chain.front()));
        sync.GetSyncManager()->SetTimeSource([this] { return now_ms; });
        sync.SetSendGetheadersCallback(
            [this](uint64_t id, const std::vector<uint256>& locator, const uint256&) {
                Peer& peer = peers.at(id);
                ++peer.asked;
                if (!peer.reachable) return false;
                if (peer.answers) wire.push_back({id, now_ms + peer.reply_ms, Answer(locator)});
                return true;
            });
    }

    // Headers after the newest locator hash, as ChainstateService::OnGetHeaders.
    std::vector<BlockHeader> Answer(const std::vector<uint256>& locator) const {
        size_t first = 0;
        for (const auto& hash : locator) {
            const auto known = height.find(hash.GetHex());
            if (known != height.end()) {
                first = known->second + 1;
                break;
            }
        }
        std::vector<BlockHeader> out;
        for (size_t h = first; h < chain.size() && out.size() < kBatch; ++h) out.push_back(chain[h]);
        return out;
    }

    // A peer connects. The node asks it for headers at once; while another
    // peer holds the download that request is refused and nothing is sent.
    void Connect(uint64_t id, uint64_t reply_ms, size_t claimed_height = SIZE_MAX) {
        uint256 none;
        none.SetNull();
        peers[id].reply_ms = reply_ms;
        peers[id].claimed_height =
            static_cast<uint32_t>(std::min(claimed_height, chain.size() - 1));
        sync.OnPeerConnected(id, peers[id].claimed_height, none, true);
        sync.RequestHeadersFromPeer(id, HeaderRequestMode::REFRESH);
    }

    uint32_t BestHeight() const {
        HeaderIndexEntry best{};
        return selector.GetBestHeaderCopy(best) ? best.height : 0;
    }

    void Disconnect(uint64_t id) {
        sync.OnPeerDisconnected(id);
        wire.erase(std::remove_if(wire.begin(), wire.end(),
                                  [id](const Reply& reply) { return reply.peer == id; }),
                   wire.end());
    }

    // Deliver replies in order. The node's timer runs once a second while it
    // waits. Stops at `until_height`, or after ten minutes.
    void Run(size_t until_height = SIZE_MAX) {
        until_height = std::min(until_height, chain.size() - 1);
        while (BestHeight() < until_height && now_ms - start_ms < 600'000) {
            if (wire.empty() || wire.front().at_ms >= now_ms + 1000) {
                now_ms += 1000;
                sync.Tick(now_ms);
                continue;
            }
            const Reply reply = wire.front();
            wire.pop_front();
            now_ms = std::max(now_ms, reply.at_ms);
            const auto result = sync.ProcessHeaders(reply.peer, reply.headers);
            ASSERT_TRUE(result.accepted);
            duplicates += result.duplicates;
        }
    }

    uint64_t ElapsedMs() const { return now_ms - start_ms; }
};

constexpr uint64_t kSlow = 1, kOther = 2, kThird = 3;

}  // namespace

// The failure from the field: the peer that holds the download needs seconds
// for a batch, and a peer that answers at once is connected and ahead.
TEST(HeaderSyncSlowPeerYields, SlowPeerHandsTheDownloadToAPeerThatIsAhead) {
    Net net(10);
    net.Connect(kSlow, 5000);
    net.Connect(kOther, 40);
    net.Run();

    EXPECT_EQ(net.BestHeight(), 10 * kBatch);
    EXPECT_EQ(net.duplicates, 0U) << "nothing is downloaded twice";
    EXPECT_EQ(net.peers[kSlow].asked, 1U) << "one slow batch is enough to notice";
    EXPECT_EQ(net.peers[kOther].asked, 9U) << "the other nine batches";
    EXPECT_EQ(net.ElapsedMs(), 5000U + 9 * 40U);
}

// A peer that answers quickly keeps the download, whoever else is connected.
TEST(HeaderSyncSlowPeerYields, FastPeerKeepsTheDownload) {
    Net net(10);
    net.Connect(kSlow, 400);
    net.Connect(kOther, 20);
    net.Run();

    EXPECT_EQ(net.BestHeight(), 10 * kBatch);
    EXPECT_EQ(net.duplicates, 0U) << "nothing is downloaded twice";
    EXPECT_EQ(net.peers[kSlow].asked, 10U);
    EXPECT_EQ(net.peers[kOther].asked, 0U);
}

// On a slow connection every peer is slow. Each is tried once and the
// download then stays with the fastest one.
TEST(HeaderSyncSlowPeerYields, WithOnlySlowPeersTheFastestOneKeepsTheDownload) {
    Net net(30);
    net.Connect(kSlow, 2000);
    net.Connect(kOther, 6000);
    net.Connect(kThird, 3000);
    net.Run();

    EXPECT_EQ(net.BestHeight(), 30 * kBatch);
    EXPECT_EQ(net.duplicates, 0U) << "nothing is downloaded twice";
    EXPECT_EQ(net.peers[kOther].asked, 1U) << "one batch to measure it";
    EXPECT_EQ(net.peers[kThird].asked, 1U) << "one batch to measure it";
    EXPECT_EQ(net.peers[kSlow].asked, 28U) << "the first batch and, back from the others, the rest";
    EXPECT_EQ(net.ElapsedMs(), 28 * 2000U + 6000U + 3000U);
}

// The download returns to a peer it left earlier. That peer is asked for what
// is missing now, not for everything since its last batch.
TEST(HeaderSyncSlowPeerYields, ReturningToAPeerDoesNotFetchAgainWhatOthersDelivered) {
    Net net(10);
    net.Connect(kSlow, 5000);
    net.Connect(kOther, 40);
    net.Run(6 * kBatch);
    net.Disconnect(kOther);
    net.Run();

    EXPECT_EQ(net.BestHeight(), 10 * kBatch);
    EXPECT_EQ(net.peers[kSlow].asked, 5U) << "the first batch and the last four";
    EXPECT_EQ(net.duplicates, 0U) << "nothing is downloaded twice";
}

// Of the peers not tried yet, the one that reports the highest chain is first.
TEST(HeaderSyncSlowPeerYields, AmongUntriedPeersTheHighestIsAskedFirst) {
    Net net(10);
    net.Connect(kSlow, 5000);
    net.Connect(kOther, 40, 5 * kBatch);
    net.Connect(kThird, 40);
    net.Run();

    EXPECT_EQ(net.BestHeight(), 10 * kBatch);
    EXPECT_EQ(net.duplicates, 0U) << "nothing is downloaded twice";
    EXPECT_EQ(net.peers[kOther].asked, 0U);
    EXPECT_EQ(net.peers[kThird].asked, 9U);
}

// A peer on pause after a failure is passed over, and does not keep the
// download from reaching the next one.
TEST(HeaderSyncSlowPeerYields, PausedPeerDoesNotStandInTheWay) {
    Net net(10);
    net.Connect(kSlow, 5000);
    net.Connect(kOther, 40);
    net.Connect(kThird, 40);
    net.sync.GetSyncManager()->MarkPeerStalled(kOther);
    net.Run();

    EXPECT_EQ(net.BestHeight(), 10 * kBatch);
    EXPECT_EQ(net.duplicates, 0U) << "nothing is downloaded twice";
    EXPECT_EQ(net.peers[kOther].asked, 0U);
    EXPECT_EQ(net.peers[kThird].asked, 9U);
}

// A peer that is not ahead of us has nothing to give, however fast it is. It
// is not asked, and does not keep the download from returning to the fastest.
TEST(HeaderSyncSlowPeerYields, PeerThatIsNotAheadIsNotAsked) {
    Net net(8);
    net.Connect(kSlow, 2000);
    net.Connect(kOther, 40, 0);  // reports height 0
    net.Connect(kThird, 3000);
    net.Run();

    EXPECT_EQ(net.BestHeight(), 8 * kBatch);
    EXPECT_EQ(net.duplicates, 0U) << "nothing is downloaded twice";
    EXPECT_EQ(net.peers[kOther].asked, 0U);
    EXPECT_EQ(net.peers[kThird].asked, 1U);
    EXPECT_EQ(net.peers[kSlow].asked, 7U);
}

// A full batch that arrives while nothing is asked for (a peer's push on
// connect) has no request to measure from. It says nothing about speed.
TEST(HeaderSyncSlowPeerYields, BatchNobodyAskedForIsNotMeasured) {
    Net net(10);
    uint256 none;
    none.SetNull();
    for (const uint64_t id : {kSlow, kOther}) {
        net.peers[id].reply_ms = 40;
        net.sync.OnPeerConnected(id, static_cast<uint32_t>(net.chain.size() - 1), none, true);
    }
    net.wire.push_back({kSlow, net.now_ms, net.Answer({net.chain.front().GetHash()})});
    net.Run();

    EXPECT_EQ(net.BestHeight(), 10 * kBatch);
    EXPECT_EQ(net.duplicates, 0U) << "nothing is downloaded twice";
    EXPECT_EQ(net.peers[kSlow].asked, 9U);
    EXPECT_EQ(net.peers[kOther].asked, 0U);
}

// The peer that takes over may never answer. The download must come back
// within half a minute, without waiting for the 15-minute stall timeout, and
// that peer is not tried a second time.
TEST(HeaderSyncSlowPeerYields, PeerThatTakesOverAndStaysSilentGivesTheDownloadBack) {
    Net net(10);
    net.Connect(kThird, 5000);  // the slow peer; the silent one sorts before it
    net.Connect(kOther, 40);
    net.peers[kOther].answers = false;
    net.Run();

    EXPECT_EQ(net.BestHeight(), 10 * kBatch);
    EXPECT_EQ(net.duplicates, 0U) << "nothing is downloaded twice";
    EXPECT_EQ(net.peers[kOther].asked, 1U) << "asked once, never again";
    EXPECT_EQ(net.peers[kThird].asked, 10U);
    EXPECT_LE(net.ElapsedMs(), 10 * 5000U + 32'000U);
}

// The request to the faster peer cannot be sent: the slow peer carries on,
// and the other one is not tried again after every batch.
TEST(HeaderSyncSlowPeerYields, UnreachablePeerLeavesTheDownloadWhereItWas) {
    Net net(10);
    net.Connect(kSlow, 5000);
    net.Connect(kOther, 40);
    net.peers[kOther].reachable = false;
    net.Run();

    EXPECT_EQ(net.BestHeight(), 10 * kBatch);
    EXPECT_EQ(net.duplicates, 0U) << "nothing is downloaded twice";
    EXPECT_EQ(net.peers[kSlow].asked, 10U);
    EXPECT_EQ(net.peers[kOther].asked, 1U) << "one failed send, not one after every batch";
    EXPECT_EQ(net.ElapsedMs(), 10 * 5000U);
}
