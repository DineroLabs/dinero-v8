#pragma once
// Light v2 (docs/design/light-v2-orchard-2026-11-30.md): the server's
// state points and range pages, checked the way a phone checks them. Included
// inside namespace dinero after wallet_v3_native_orchard_spend_checks.h
// (OrchardCreationFixture, NativeV3IndexScope, ServiceProofTerminal).

namespace dinero {
namespace light_v2_test {
// DNORST02 field offsets (section 3.2 of the design). The phone reads these
// from the preimage only after SHA-256(preimage) matched the coinbase DNRS.
constexpr size_t kPreimageSize = 388, kPreimageSizeV1 = 356, kHeight = 184, kParent = 188, kAnchor = 220, kTreeSize = 252,
    kNullifierCount = 300;
uint64_t Le(const std::vector<uint8_t>& b, size_t at, size_t width) {
    uint64_t n = 0;
    for (size_t i = 0; i < width; ++i) n |= uint64_t(b.at(at + i)) << (8 * i);
    return n;
}
uint256 Hash32(const std::vector<uint8_t>& b, size_t at) {
    uint256 h;
    std::copy_n(b.begin() + at, 32, h.begin());
    return h;
}
uint256 RawHash(const std::string& hex) {
    const auto bytes = util::HexToBytes(hex);
    uint256 h;
    if (bytes.size() != 32) throw std::runtime_error("bad raw hash");
    std::copy(bytes.begin(), bytes.end(), h.begin());
    return h;
}
std::vector<uint256> Branch(const din::Json& array) {
    std::vector<uint256> out;
    for (const auto& item : array) out.push_back(RawHash(item.asString()));
    return out;
}
struct CheckedState {
    uint32_t height;
    uint256 anchor;
    uint64_t tree_size, nullifier_count;
};
// The phone's state point check, against the header it validated itself.
CheckedState CheckStatePoint(const din::Json& point, const BlockHeader& header) {
    const auto preimage = util::HexToBytes(point["preimage_hex"].asString());
    uint256 root;
    crypto::CSHA256().Write(preimage.data(), preimage.size()).Finalize(root.data);
    if (root != RawHash(point["root"].asString())) throw std::runtime_error("root is not SHA-256(preimage)");
    const auto coinbase_bytes = util::HexToBytes(point["coinbase_hex"].asString());
    const auto coinbase = ParsedTransaction::DecodeExact(coinbase_bytes, TransactionReadMode::HistoricalOnly);
    const auto committed = consensus::FindStateCommitment(coinbase.Historical(), consensus::StateCommitmentEncoding::Orchard);
    if (committed.status != consensus::StateCommitmentStatus::Ok || committed.root != root)
        throw std::runtime_error("coinbase does not commit to this root");
    if (FoldTransactionMerkleBranch(coinbase.GetTxid().AsUint256(), 0, Branch(point["coinbase_branch"])) !=
        header.merkle_root) throw std::runtime_error("coinbase branch does not reach the header");
    // The network's parameters select the format: DNORST02 (mainnet from
    // 150000, adds the parent catalog digest) or DNORST01 (dormant catalog
    // commitment, e.g. regtest). The shared fields have the same offsets.
    const bool v2 = Params().orchard_catalog_commitment_activation_height != UINT32_MAX &&
        Le(preimage, kHeight, 4) >= Params().orchard_catalog_commitment_activation_height;
    if (preimage.size() != (v2 ? kPreimageSize : kPreimageSizeV1) || !std::equal(preimage.begin(), preimage.begin() + 8,
            reinterpret_cast<const uint8_t*>(v2 ? "DNORST02" : "DNORST01")))
        throw std::runtime_error("preimage format does not match the network's parameters");
    if (Hash32(preimage, kParent) != header.prev_block_hash) throw std::runtime_error("parent hash mismatch");
    return {uint32_t(Le(preimage, kHeight, 4)), Hash32(preimage, kAnchor), Le(preimage, kTreeSize, 8),
        Le(preimage, kNullifierCount, 8)};
}
BlockHeader HeaderOf(const std::shared_ptr<ChainstateService>& service, const std::string& display_hash) {
    const auto body = service->getRuntimeBlockByHash(uint256::FromHexUnsafe(display_hash));
    if (!body.ok()) throw std::runtime_error("header unavailable");
    return (*body)->IsOrchardProfile() ? (*body)->Orchard().Header() : (*body)->Historical().header;
}
din::Json CallLight(DaemonContext& daemon, const char* method, const din::Json& params) {
    registerBlockchainMethodsContextForTest();
    ExecutionContext ctx; ctx.daemon = &daemon;
    const auto* call = g_rpcRegistry.lookup(method);
    if (!call) throw std::runtime_error(std::string("not registered: ") + method);
    return (*call)(ctx, params);
}
din::Json Cursor(uint32_t height, const std::string& hash, uint32_t position) {
    din::Json c; c["height"] = Json::UInt64(height); c["block_hash"] = hash; c["position"] = Json::UInt64(position);
    return c;
}
// Shield into the account, then spend from it: two Orchard transactions in
// two different blocks, with an empty block after each.
void ShieldThenSpend(OrchardCreationFixture& f) {
    std::string error;
    if (f.wallet->RecoverActiveWalletFromCanonicalSource(&error) != WalletService::CanonicalRecovery::AppliedPrefix)
        throw std::runtime_error(error);
    f.context.tx_ingress = f.f.ingress.get();
    auto ctx = f.RequestContext();
    const auto created = rpc_context_wallet_orchard_createaccount(ctx, OrchardCreationRequest());
    if (created.isMember("error")) throw std::runtime_error(created.toStyledString());
    const auto [body, bundle] = f.Shield(f.AccountKeys()); (void)bundle;
    (void)f.Mine(body);
    f.MineEmpty();
    if (f.wallet->RecoverActiveWalletFromCanonicalSource(&error) != WalletService::CanonicalRecovery::AppliedPrefix)
        throw std::runtime_error(error);
    const std::vector<uint8_t> program(32, 0x5a);
    din::Json request, output;
    request["account"] = Json::UInt64(3);
    request["expected_revision"] = Json::UInt64(f.Account().revision);
    std::vector<uint8_t> id(32); id[0] = 0x92;
    request["request_id"] = util::hex(id);
    request["fee_una"] = Json::UInt64(10000);
    request["payments"] = din::arr(); request["outputs"] = din::arr();
    output["address"] = bech32::Encode("rdin", 1, program, bech32::Encoding::BECH32M);
    output["amount_una"] = Json::UInt64(100000);
    request["outputs"].append(output);
    const auto queued = rpc_context_wallet_orchard_queuespend(ctx, request);
    if (queued.isMember("error")) throw std::runtime_error(queued.toStyledString());
    {
        auto use = WalletService::AcquireWalletUse(f.wallet);
        orchard::Hash op{}; std::copy(id.begin(), id.end(), op.begin());
        if (ServiceProofTerminal(use->OrchardProofs(), op) != wallet::OrchardProofJobs::State::Succeeded)
            throw std::runtime_error("spend proof did not succeed");
    }
    din::Json finish; finish["account"] = Json::UInt64(3); finish["request_id"] = request["request_id"];
    const auto finished = rpc_context_wallet_orchard_finishspend(ctx, finish);
    if (finished.isMember("error") || !finished["admitted"].asBool()) throw std::runtime_error(finished.toStyledString());
    const auto pooled = f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(finished["txid"].asString()));
    if (!pooled || !f.Mine(pooled->tx)) throw std::runtime_error("spend not mined");
    f.MineEmpty();
    f.context.tx_ingress = nullptr;
}
struct Scan {
    std::vector<din::Json> pages;
    CheckedState end{};
    std::vector<orchard::Hash> cmx;   // every action's note commitment, in chain order
    uint64_t nullifiers = 0;
};
// The phone's range scan (section 3.3): every page, every branch, then the
// rebuilt tree must equal the committed anchor and size at `to`.
Scan PhoneScan(OrchardCreationFixture& f, const std::string& to_hash, din::Json cursor, size_t max_pages = 16,
    const std::function<void(din::Json&)>& tamper = {}) {
    Scan scan;
    std::optional<std::pair<uint32_t, uint32_t>> last;
    for (size_t i = 0; i < max_pages; ++i) {
        din::Json params; params["to_hash"] = to_hash; params["cursor"] = cursor;
        auto page = CallLight(f.context, "blockchain.orchard.range", params);
        if (page.isMember("error")) throw std::runtime_error(page.toStyledString());
        if (tamper) tamper(page);
        for (const auto& t : page["transactions"]) {
            const std::pair<uint32_t, uint32_t> at{t["height"].asUInt(), t["position"].asUInt()};
            if (last && !(*last < at)) throw std::runtime_error("transactions not in chain order");
            last = at;
            const auto raw = util::HexToBytes(t["tx_hex"].asString());
            const auto tx = ParsedTransaction::DecodeExact(raw, TransactionReadMode::StagedOrchard);
            if (FoldTransactionMerkleBranch(tx.GetTxid().AsUint256(), at.second, Branch(t["branch"])) !=
                HeaderOf(f.f.service, t["block_hash"].asString()).merkle_root)
                throw std::runtime_error("transaction branch does not reach its header");
            const auto& facts = tx.Orchard().UnverifiedFacts();
            for (size_t a = 0; a < facts.action_count; ++a) {
                orchard::Hash h; std::copy(std::begin(facts.commitments[a]), std::end(facts.commitments[a]), h.begin());
                scan.cmx.push_back(h);
            }
            scan.nullifiers += facts.action_count;
        }
        scan.pages.push_back(page);
        if (page["next"].isNull()) {
            scan.end = CheckStatePoint(page["statepoint"], HeaderOf(f.f.service, to_hash));
            return scan;
        }
        cursor = page["next"];
    }
    throw std::runtime_error("range did not finish");
}
bool Complete(const Scan& scan) {
    const auto frontier = orchard::OrchardFrontier::Empty().Append(scan.cmx);
    uint256 root; std::copy(frontier.Root().begin(), frontier.Root().end(), root.begin());
    return root == scan.end.anchor && frontier.Size() == scan.end.tree_size &&
        scan.nullifiers == scan.end.nullifier_count;
}
} // namespace light_v2_test

// Every height from activation to the tip has a state point the phone accepts,
// and the committed tree size moves only in blocks with Orchard actions.
TEST(LightV2OrchardReads, EveryStatePointVerifiesAgainstItsOwnHeader) {
    using namespace light_v2_test;
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f, "light-v2-statepoints");
    ASSERT_NO_THROW(ShieldThenSpend(f));
    const uint32_t activation = Params().orchard_activation_height;
    const uint32_t tip = uint32_t(f.f.service->GetActiveTip()->height);
    ASSERT_GE(tip, activation + 4);
    uint64_t previous_size = 0, grew = 0;
    for (uint32_t h = activation; h <= tip; ++h) {
        din::Json params; params["height"] = Json::UInt64(h);
        const auto point = CallLight(f.context, "blockchain.orchard.statepoint", params);
        ASSERT_FALSE(point.isMember("error")) << h << point.toStyledString();
        CheckedState state{};
        ASSERT_NO_THROW(state = CheckStatePoint(point, HeaderOf(f.f.service, point["block_hash"].asString()))) << h;
        EXPECT_EQ(state.height, h);
        EXPECT_GE(state.tree_size, previous_size);
        EXPECT_EQ(state.nullifier_count, state.tree_size);
        grew += state.tree_size != previous_size;
        previous_size = state.tree_size;
    }
    EXPECT_EQ(grew, 2u);   // the shield block and the spend block, nothing else
    din::Json before; before["height"] = Json::UInt64(activation - 1);
    EXPECT_EQ(CallLight(f.context, "blockchain.orchard.statepoint", before)["error"]["data"]["light_error"].asString(),
        "chain_mismatch");
    din::Json after; after["height"] = Json::UInt64(tip + 1);
    EXPECT_EQ(CallLight(f.context, "blockchain.orchard.statepoint", after)["error"]["data"]["light_error"].asString(),
        "chain_mismatch");
}

// The phone scans (activation-1, tip] from the empty frontier and rebuilds the
// committed tree. Dropping a transaction or an action, or reordering, fails.
TEST(LightV2OrchardReads, RangeScanRebuildsTheCommittedTreeAndCatchesOmissions) {
    using namespace light_v2_test;
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f, "light-v2-range");
    ASSERT_NO_THROW(ShieldThenSpend(f));
    const uint32_t activation = Params().orchard_activation_height;
    const auto tip_hash = f.f.service->GetActiveTip()->hash.GetHex();
    const auto first = f.f.db.getBlockHashByHeight(int(activation));
    ASSERT_TRUE(first.ok());
    const auto cursor = Cursor(activation, first->GetHex(), 0);

    Scan scan;
    ASSERT_NO_THROW(scan = PhoneScan(f, tip_hash, cursor));
    ASSERT_EQ(scan.pages.size(), 1u);
    EXPECT_EQ(scan.pages[0]["transactions"].size(), 2u);
    EXPECT_TRUE(Complete(scan));

    // A server that leaves out the spend: the tree no longer matches.
    Scan dropped;
    ASSERT_NO_THROW(dropped = PhoneScan(f, tip_hash, cursor, 16, [](din::Json& page) {
        din::Json kept = din::arr(); kept.append(page["transactions"][0]); page["transactions"] = kept;
    }));
    EXPECT_FALSE(Complete(dropped));
    // A server that reorders the two transactions: refused before the tree.
    EXPECT_THROW(PhoneScan(f, tip_hash, cursor, 16, [](din::Json& page) {
        din::Json swapped = din::arr(); swapped.append(page["transactions"][1]); swapped.append(page["transactions"][0]);
        page["transactions"] = swapped;
    }), std::runtime_error);
    // A server that alters a transaction: its branch no longer reaches the header.
    EXPECT_THROW(PhoneScan(f, tip_hash, cursor, 16, [](din::Json& page) {
        auto hex = page["transactions"][0]["tx_hex"].asString();
        hex[hex.size() - 3] = hex[hex.size() - 3] == '0' ? '1' : '0';
        page["transactions"][0]["tx_hex"] = hex;
    }), std::exception);
}

// Pages split only between whole transactions and resume at the cursor; a
// cursor or end block that is not on the active chain is refused.
TEST(LightV2OrchardReads, PagesResumeAtTheCursorAndStayOnOneChain) {
    using namespace light_v2_test;
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f, "light-v2-pages");
    ASSERT_NO_THROW(ShieldThenSpend(f));
    const uint32_t activation = Params().orchard_activation_height;
    const auto tip_hash = f.f.service->GetActiveTip()->hash;
    const auto first = f.f.db.getBlockHashByHeight(int(activation));
    ASSERT_TRUE(first.ok());

    // Service-level page size of one byte: one transaction per page.
    auto page = f.f.service->getOrchardRangePage(tip_hash, {activation, *first, 0}, {1});
    ASSERT_TRUE(page.ok());
    ASSERT_EQ(page->transactions.size(), 1u);
    ASSERT_TRUE(page->next);
    EXPECT_FALSE(page->end);
    const auto shield_height = page->transactions[0].height;
    EXPECT_GT(page->next->height, shield_height);
    auto second = f.f.service->getOrchardRangePage(tip_hash, *page->next, {1});
    ASSERT_TRUE(second.ok());
    ASSERT_EQ(second->transactions.size(), 1u);
    EXPECT_FALSE(second->next);
    ASSERT_TRUE(second->end);
    EXPECT_EQ(second->end->block_hash, tip_hash);
    // Resuming inside a block after its only Orchard transaction skips it, so
    // the phone's completeness check (not the server) is what catches a bad cursor.
    auto past = f.f.service->getOrchardRangePage(tip_hash,
        {shield_height, page->transactions[0].block_hash, page->transactions[0].position + 1}, {1});
    ASSERT_TRUE(past.ok());
    EXPECT_EQ(past->transactions.size(), 1u);

    // Not on the active chain.
    uint256 other = tip_hash; other.begin()[0] ^= 1;
    EXPECT_EQ(f.f.service->getOrchardRangePage(other, {activation, *first, 0}).status(), Status::NotFound);
    EXPECT_EQ(f.f.service->getOrchardRangePage(tip_hash, {activation, other, 0}).status(), Status::NotFound);
    din::Json params; params["to_hash"] = other.GetHex(); params["cursor"] = Cursor(activation, first->GetHex(), 0);
    EXPECT_EQ(CallLight(f.context, "blockchain.orchard.range", params)["error"]["data"]["light_error"].asString(),
        "chain_mismatch");
    // Cursor below activation or past the end.
    EXPECT_EQ(f.f.service->getOrchardRangePage(tip_hash, {activation - 1, *first, 0}).status(), Status::Invalid);
}
// Cost: the history walk runs once; after that a request reads only the undo
// records of blocks that arrived since the last request, so repeated phone
// requests do not hold the chain lock for a walk back to activation.
TEST(LightV2OrchardReads, RepeatedReadsWalkOnlyBlocksThatArrivedSinceTheLastRead) {
    using namespace light_v2_test;
    OrchardCreationFixture f;
    f.MineEmpty(); f.MineEmpty(); f.MineEmpty();
    const uint32_t activation = Params().orchard_activation_height;
    auto tip = [&] { return uint32_t(f.f.service->GetActiveTip()->height); };
    const auto before = OrchardLightUndoReads();
    ASSERT_TRUE(f.f.service->getOrchardStatePoint(tip()).ok());
    EXPECT_EQ(OrchardLightUndoReads() - before, uint64_t(tip() - activation + 1));   // first read: whole history once

    auto reads = OrchardLightUndoReads();
    ASSERT_TRUE(f.f.service->getOrchardStatePoint(activation).ok());
    ASSERT_TRUE(f.f.service->getOrchardStatePoint(tip()).ok());
    EXPECT_EQ(OrchardLightUndoReads() - reads, 0u);                                  // same tip: nothing

    f.MineEmpty();
    reads = OrchardLightUndoReads();
    ASSERT_TRUE(f.f.service->getOrchardStatePoint(tip()).ok());
    EXPECT_EQ(OrchardLightUndoReads() - reads, 1u);                                  // one new block: one record

    f.MineEmpty(); f.MineEmpty();
    reads = OrchardLightUndoReads();
    const auto first = f.f.db.getBlockHashByHeight(int(activation));
    ASSERT_TRUE(first.ok());
    const auto page = f.f.service->getOrchardRangePage(f.f.service->GetActiveTip()->hash, {activation, *first, 0});
    ASSERT_TRUE(page.ok());
    ASSERT_TRUE(page->end);
    EXPECT_EQ(OrchardLightUndoReads() - reads, 2u);                                  // two new blocks: two records
    // Every state point is still served from the cache, and still verified.
    for (uint32_t h = activation; h <= tip(); ++h) {
        din::Json params; params["height"] = Json::UInt64(h);
        const auto point = CallLight(f.context, "blockchain.orchard.statepoint", params);
        ASSERT_FALSE(point.isMember("error")) << h << point.toStyledString();
        EXPECT_NO_THROW(CheckStatePoint(point, HeaderOf(f.f.service, point["block_hash"].asString()))) << h;
    }
}
// Reorg: the cache drops the replaced branch, walks only the new blocks, and
// every state point on the new chain still verifies; the old branch is refused.
TEST(LightV2OrchardReads, AReorgReplacesTheCachedBranchAndOnlyTheNewBlocksAreRead) {
    using namespace light_v2_test;
    OrchardCreationFixture f;
    const uint32_t activation = Params().orchard_activation_height;
    const auto [body, bundle] = f.Shield(f.AccountKeys()); (void)bundle;
    // The shield stays below the fork: this fixture has no mempool hand-off
    // for disconnected Orchard transactions, and the cache is what is tested.
    const auto shield_block = f.Mine(body);
    ASSERT_TRUE(shield_block);
    auto tip = [&] { return uint32_t(f.f.service->GetActiveTip()->height); };
    const uint32_t fork = tip();                           // last block both branches share
    f.MineEmpty(); f.MineEmpty(); f.MineEmpty();
    std::vector<uint256> old_hashes;
    for (uint32_t h = fork + 1; h <= tip(); ++h) old_hashes.push_back(*f.f.db.getBlockHashByHeight(int(h)));
    const auto old_tip = f.f.service->GetActiveTip()->hash;
    ASSERT_TRUE(f.f.service->getOrchardStatePoint(tip()).ok());   // cache holds the old branch

    // This fixture's default consumer has no reorg preparation; use one that does.
    f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    std::string error;
    ASSERT_TRUE(f.f.service->InvalidateBlock(old_hashes.front(), error)) << error;
    ASSERT_EQ(tip(), fork);
    // No request while the chain is short: the cache next sees a different
    // branch of the same height and must replace every entry above the fork.
    // A block built with the old branch's payout and timestamp can reproduce
    // its invalidated hash. Give the replacement branch a different payout.
    ASSERT_NE(f.receive_address, OrchardMiningPayout);
    (void)f.MineToWallet(); (void)f.MineToWallet(); (void)f.MineToWallet();
    ASSERT_EQ(tip(), fork + 3);
    for (uint32_t h = fork + 1; h <= tip(); ++h)
        ASSERT_NE(*f.f.db.getBlockHashByHeight(int(h)), old_hashes[h - fork - 1]) << h;
    auto reads = OrchardLightUndoReads();
    ASSERT_TRUE(f.f.service->getOrchardStatePoint(tip()).ok());
    EXPECT_EQ(OrchardLightUndoReads() - reads, 3u);                // only the three new blocks

    for (uint32_t h = activation; h <= tip(); ++h) {
        din::Json params; params["height"] = Json::UInt64(h);
        const auto point = CallLight(f.context, "blockchain.orchard.statepoint", params);
        ASSERT_FALSE(point.isMember("error")) << h << point.toStyledString();
        EXPECT_EQ(point["block_hash"].asString(), f.f.db.getBlockHashByHeight(int(h))->GetHex()) << h;
        EXPECT_NO_THROW(CheckStatePoint(point, HeaderOf(f.f.service, point["block_hash"].asString()))) << h;
    }
    const auto first = f.f.db.getBlockHashByHeight(int(activation));
    ASSERT_TRUE(first.ok());
    din::Json stale; stale["to_hash"] = old_tip.GetHex(); stale["cursor"] = Cursor(activation, first->GetHex(), 0);
    EXPECT_EQ(CallLight(f.context, "blockchain.orchard.range", stale)["error"]["data"]["light_error"].asString(),
        "chain_mismatch");
    Scan scan;
    ASSERT_NO_THROW(scan = PhoneScan(f, f.f.service->GetActiveTip()->hash.GetHex(), Cursor(activation, first->GetHex(), 0)));
    EXPECT_TRUE(Complete(scan));

    // The tip moving back without a replacement: the cache drops the top and
    // reads nothing.
    const auto top = f.f.service->GetActiveTip()->hash;
    ASSERT_TRUE(f.f.service->InvalidateBlock(top, error)) << error;
    reads = OrchardLightUndoReads();
    ASSERT_TRUE(f.f.service->getOrchardStatePoint(tip()).ok());
    EXPECT_EQ(OrchardLightUndoReads() - reads, 0u);
    EXPECT_EQ(f.f.service->getOrchardStatePoint(tip() + 1).status(), Status::NotFound);
}

TEST(LightV2OrchardReads, SnapshotSuffixMatchesArchiveAndRejectsMissingPostBaseUndo) {
    OrchardCreationFixture f;
    const auto [body, bundle] = f.Shield(f.AccountKeys()); (void)bundle;
    (void)f.Mine(body);
    f.MineEmpty(); // the base contains an existing tree and no new actions
    const auto floor = f.f.db.getOrchardState();
    ASSERT_TRUE(floor.ok());
    ASSERT_GT(floor->tree_size, 0u);
    ASSERT_GT(floor->height, Params().orchard_activation_height);
    f.MineEmpty();
    f.MineEmpty();
    const auto tip = f.f.db.getOrchardState();
    ASSERT_TRUE(tip.ok());
    const auto base_point = f.f.service->getOrchardStatePoint(floor->height);
    const auto tip_point = f.f.service->getOrchardStatePoint(tip->height);
    ASSERT_TRUE(base_point.ok());
    ASSERT_TRUE(tip_point.ok());

    OrchardLightHistory history;
    const auto* files = f.context.block_storage.get();
    const auto reads = OrchardLightUndoReads();
    auto point = ReadOrchardStatePointUnderLock(f.f.db, files, history, floor->block_hash, floor->height, &*floor);
    ASSERT_TRUE(point.ok());
    EXPECT_EQ(point->preimage, base_point->preimage);
    EXPECT_EQ(OrchardLightUndoReads() - reads, tip->height - floor->height);
    auto suffix = ReadOrchardRangePageUnderLock(f.f.db, files, history, tip->block_hash,
        tip->height, {floor->height, floor->block_hash, 0}, {}, &*floor);
    ASSERT_TRUE(suffix.ok());
    ASSERT_TRUE(suffix->end);
    EXPECT_TRUE(suffix->transactions.empty());
    EXPECT_EQ(suffix->end->preimage, tip_point->preimage);
    EXPECT_EQ(ReadOrchardRangePageUnderLock(f.f.db, files, history, tip->block_hash,
        tip->height, {floor->height - 1, floor->block_hash, 0}, {}, &*floor).status(), Status::Internal);

    auto different = *floor;
    ++different.tree_size;
    EXPECT_EQ(history.Refresh(f.f.db, &different), Status::Corruption);
    EXPECT_TRUE(history.ByHeight().empty());
    // Losing a real suffix record cannot move the authenticated boundary.
    const auto undo = std::string("O1U") + std::string(reinterpret_cast<const char*>(tip->block_hash.data), 32);
    using Rows = ChainDBTransactionReadTestPeer;
    const auto original = Rows::HandoffOrchardRow(f.f.db, undo);
    Rows::HandoffDeleteOrchardRow(f.f.db, f.f.token, undo);
    EXPECT_EQ(history.Refresh(f.f.db, &*floor), Status::Corruption);
    EXPECT_TRUE(history.ByHeight().empty());
    Rows::HandoffPutOrchardRow(f.f.db, f.f.token, undo, original);
    ASSERT_EQ(history.Refresh(f.f.db, &*floor), Status::Ok);
    ASSERT_EQ(history.Refresh(f.f.db), Status::Ok);
    EXPECT_EQ(history.ByHeight().begin()->first, Params().orchard_activation_height);
}
} // namespace dinero
