// One getheaders request has one reply (2026-12-26).
//
// A peer that is ahead pushes a batch of headers when we connect, and we ask
// it for headers at the same moment. A fresh v8.2.11 node took the push for the
// reply, asked again, then took the real reply (now all duplicates) for the
// reply to that second request and asked once more. From then on two request
// chains ran side by side and every batch was downloaded twice.
//
// These tests drive the real HeaderSyncP2P against a peer that answers
// getheaders the way ChainstateService::OnGetHeaders does. No sockets, no
// sleeps. gtest EXPECT/ASSERT only (scripts/ci/check_test_assertions.py).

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
constexpr uint64_t kPeer = 1;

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

BlockHeader MakeGenesis() {
    uint256 none;
    none.SetNull();
    return MakeHeader(none, 1000000);
}

// `count` headers on top of `chain`; `first_time` keeps two branches apart.
void Extend(std::vector<BlockHeader>& chain, size_t count, uint32_t first_time) {
    for (size_t i = 0; i < count; ++i) {
        chain.push_back(MakeHeader(chain.back().GetHash(),
                                   first_time + static_cast<uint32_t>(i)));
    }
}

// The serving side: headers after the newest locator hash on its chain.
struct RemotePeer {
    std::vector<BlockHeader> chain;  // chain[0] is genesis
    std::map<std::string, size_t> height;

    explicit RemotePeer(std::vector<BlockHeader> headers) : chain(std::move(headers)) {
        for (size_t h = 0; h < chain.size(); ++h) height[chain[h].GetHash().GetHex()] = h;
    }

    std::vector<BlockHeader> Slice(size_t first, size_t count) const {
        std::vector<BlockHeader> out;
        for (size_t h = first; h < chain.size() && out.size() < count; ++h) {
            out.push_back(chain[h]);
        }
        return out;
    }

    std::vector<BlockHeader> Answer(const std::vector<uint256>& locator) const {
        for (const auto& hash : locator) {
            const auto known = height.find(hash.GetHex());
            if (known != height.end()) return Slice(known->second + 1, kBatch);
        }
        return Slice(0, kBatch);
    }
};

struct Sync {
    HeaderChainSelector selector;
    HeaderSyncP2P sync{&selector};
    RemotePeer peer;
    std::deque<std::vector<BlockHeader>> wire;  // messages from the peer, in order
    size_t requests = 0;
    size_t delivered = 0;
    size_t most_replies_on_the_way = 0;

    explicit Sync(std::vector<BlockHeader> peer_chain) : peer(std::move(peer_chain)) {
        SelectParams(Chain::REGTEST);  // header validation consults Params()
        EXPECT_TRUE(selector.AddHeader(peer.chain.front()));
        sync.SetSendGetheadersCallback(
            [this](uint64_t, const std::vector<uint256>& locator, const uint256&) {
                ++requests;
                wire.push_back(peer.Answer(locator));
                return true;
            });
    }

    // What the node does when the peer connects: register it and ask.
    void Connect() {
        uint256 none;
        none.SetNull();
        sync.OnPeerConnected(kPeer, static_cast<uint32_t>(peer.chain.size() - 1), none, true);
        ASSERT_TRUE(sync.RequestHeadersFromPeer(kPeer, HeaderRequestMode::REFRESH));
    }

    void Run() {
        while (!wire.empty()) {
            // Every queued message except pushed ones answers a request.
            most_replies_on_the_way = std::max(most_replies_on_the_way, wire.size());
            const auto message = wire.front();
            wire.pop_front();
            ++delivered;
            ASSERT_TRUE(sync.ProcessHeaders(kPeer, message).accepted);
            ASSERT_LT(delivered, 1000U) << "the download never ends";
        }
    }

    uint32_t BestHeight() const {
        HeaderIndexEntry best{};
        return selector.GetBestHeaderCopy(best) ? best.height : 0;
    }

    uint256 BestHash() const {
        HeaderIndexEntry best{};
        return selector.GetBestHeaderCopy(best) ? best.hash : uint256();
    }
};

std::vector<BlockHeader> MakeChain(size_t length) {
    std::vector<BlockHeader> chain{MakeGenesis()};
    Extend(chain, length, 2000000);
    return chain;
}

}  // namespace

// The failure from the field: the push arrives before the reply.
TEST(HeaderSyncOneRequestChain, PushedCopyOfTheFirstBatchStartsNoSecondChain) {
    Sync s(MakeChain(4 * kBatch));
    s.Connect();
    s.wire.push_front(s.peer.Slice(1, kBatch));  // the peer's unasked push
    s.Run();

    EXPECT_EQ(s.BestHeight(), 4 * kBatch);
    EXPECT_EQ(s.requests, 4U) << "each of the four batches must be asked for once";
    EXPECT_EQ(s.delivered, 5U) << "four replies and the one push";
    EXPECT_LE(s.most_replies_on_the_way, 2U) << "the push plus one reply at most";
}

// Same two messages, other order: the reply first, then the push.
TEST(HeaderSyncOneRequestChain, PushAfterTheFirstReplyStartsNoSecondChain) {
    Sync s(MakeChain(4 * kBatch));
    s.Connect();
    s.wire.push_back(s.peer.Slice(1, kBatch));
    s.Run();

    EXPECT_EQ(s.BestHeight(), 4 * kBatch);
    EXPECT_EQ(s.requests, 4U);
    EXPECT_EQ(s.delivered, 5U);
}

// A node that already has headers, but no blocks, still reports block height 0
// when it connects, so the peer pushes headers 1..2000 again. The push cannot
// be told from the reply of a peer on a deep fork, so it may cost one extra
// request. It must not walk the whole stored history a second time.
TEST(HeaderSyncOneRequestChain, PushOfOldHeadersCostsOneRequestNotAWalk) {
    const auto chain = MakeChain(10 * kBatch);
    Sync s(chain);
    for (size_t h = 1; h <= 6 * kBatch; ++h) ASSERT_TRUE(s.selector.AddHeader(chain[h]));
    s.Connect();
    s.wire.push_front(s.peer.Slice(1, kBatch));
    s.Run();

    EXPECT_EQ(s.BestHeight(), 10 * kBatch);
    // The four missing batches and the one extra; the push is the sixth message.
    EXPECT_EQ(s.requests, 5U);
    EXPECT_EQ(s.delivered, 6U);
}

// Guard for the other direction. A peer on a branch that left ours long ago
// knows none of our recent hashes and answers from genesis. Those batches can
// be all duplicates, and following them is the only way to reach its branch.
TEST(HeaderSyncOneRequestChain, DuplicateBatchesStillLeadToADeepFork) {
    std::vector<BlockHeader> ours{MakeGenesis()};
    Extend(ours, 3000, 2000000);
    std::vector<BlockHeader> theirs{MakeGenesis()};
    Extend(theirs, 5000, 7000000);

    Sync s(theirs);
    for (size_t h = 1; h < ours.size(); ++h) ASSERT_TRUE(s.selector.AddHeader(ours[h]));
    // Their first 2500 headers are already stored, as after a restart.
    for (size_t h = 1; h <= 2500; ++h) ASSERT_TRUE(s.selector.AddHeader(theirs[h]));
    ASSERT_EQ(s.BestHash(), ours.back().GetHash());

    s.Connect();
    s.Run();

    EXPECT_EQ(s.BestHeight(), 5000U);
    EXPECT_EQ(s.BestHash(), theirs.back().GetHash());
    // 1-2000 (duplicates), 2001-4000, 4001-5000.
    EXPECT_EQ(s.requests, 3U);
}
