#pragma once
#include "daemon/services/orchard_fork_baseline.h"
namespace dinero {
#ifdef DINERO_TEST_ORCHARD_ORIGIN
namespace {
// Orchard state observed live while the selected tip was at one block.
struct ObservedOrchardState {
    storage::OrchardStoredState state;storage::OrchardCommitmentSets sets;
    std::vector<uint256> nullifiers;std::vector<std::pair<uint256,uint64_t>> anchors;
    std::string catalog,parent_catalog;
    void Observe(const ChainDB& db) {
        state=*db.getOrchardState();sets=*db.getOrchardCommitmentSets(state);
        nullifiers.clear();anchors.clear();
        ASSERT_EQ(db.forEachOrchardNullifier([&](const auto& nf,const auto&){nullifiers.push_back(nf);return true;}),Status::Ok);
        ASSERT_EQ(db.forEachOrchardAnchor([&](const auto& a,uint64_t n){anchors.push_back({a,n});return true;}),Status::Ok);
        catalog=*db.getOrchardCatalogState(state.block_hash);
        parent_catalog=*db.getOrchardCatalogState(storage::catalog::State::Decode(catalog).parent);
    }
};
// Selected chain A102..A<last>, built through the canonical pool.
std::vector<CBlockIndex*> BuildSelected(CanonicalPoolFixture& f,uint32_t last,
    std::map<uint32_t,ObservedOrchardState>* observed=nullptr) {
    std::vector<CBlockIndex*> chain;
    const auto first=f.Build();EXPECT_TRUE(first);EXPECT_TRUE(f.Submit(first->WireBytes()).connected);
    chain.push_back(f.f.service->GetActiveTip());
    if(observed)(*observed)[102].Observe(f.f.db);
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    for(uint32_t height=103;height<=last;++height) {
        const auto next=assembler.CreateOrchardBlock(OrchardMiningPayout);EXPECT_TRUE(next);
        EXPECT_TRUE(f.Submit(next->WireBytes()).connected);
        chain.push_back(f.f.service->GetActiveTip());
        if(observed)(*observed)[height].Observe(f.f.db);
    }
    return chain;
}
std::vector<const CBlockIndex*> Outgoing(const std::vector<CBlockIndex*>& chain,uint32_t fork) {
    std::vector<const CBlockIndex*> out;
    for(auto it=chain.rbegin();it!=chain.rend() && (*it)->height>fork;++it)out.push_back(*it);
    return out;
}
const CBlockIndex* At(const std::vector<CBlockIndex*>& chain,uint32_t height) {
    for(auto* n:chain)if(n->height==height)return n;
    return nullptr;
}
}
// Real Orchard spends above F: the transfer (103) and the exit (104) each add
// nullifiers and an anchor that the rollback must remove exactly.
TEST(OrchardForkBaseline, MatchesSetsObservedWhenChainWasAtFork) {
    CatalogCommitmentFromActivation catalog;OrchardCycleFixture f;std::map<uint32_t,ObservedOrchardState> seen;
    const auto receiver=orchard::WalletKeys::FromSeed(std::array<uint8_t,64>{53},0);
    const auto recipient=orchard::WalletKeys::FromSeed(std::array<uint8_t,64>{55},0);
    const auto [shield,shield_bundle]=f.Shield(receiver);
    (void)f.Mine(shield);ASSERT_NO_FATAL_FAILURE(seen[102].Observe(f.f.db));
    auto* fork=f.f.service->GetActiveTip();ASSERT_EQ(fork->height,102u);
    const auto empty=orchard::OrchardFrontier::Empty();
    const auto shield_leaves=CycleCommitments(shield_bundle.Authorization());
    const auto shield_frontier=empty.Append(shield_leaves);
    auto [note,note_index]=CycleReceive(receiver,shield_bundle.Authorization());
    const auto witness=orchard::WalletWitness::ForAppendedLeaf(empty,shield_leaves,note_index);
    const std::vector<orchard::WalletSpendInput> spend{{note,witness}};
    const std::vector<orchard::WalletPayment> payment{{400000,recipient.Receiver(orchard::WalletScope::External,{})}};
    const auto transfer_bundle=orchard::WalletBundlePlan::PrepareSpend(receiver,spend,shield_frontier.Root(),payment)
        .Prove(orchard::SigningContext::Create(f.Domain(),0,{}, {},100000));
    (void)f.Mine(MempoolTransaction::FromOrchard(
        orchard::TransactionEnvelope::Create(0,{}, {},100000,transfer_bundle.Bytes())));
    auto* a103=f.f.service->GetActiveTip();
    const auto transfer_leaves=CycleCommitments(transfer_bundle.Authorization());
    const auto transfer_frontier=shield_frontier.Append(transfer_leaves);
    auto [received,received_index]=CycleReceive(recipient,transfer_bundle.Authorization());
    const auto received_witness=orchard::WalletWitness::ForAppendedLeaf(shield_frontier,transfer_leaves,received_index);
    const std::vector<orchard::WalletSpendInput> withdrawal{{received,received_witness}};
    const std::vector<orchard::TransparentOutput> cash{{300000,f.f.script}};
    const auto exit_bundle=orchard::WalletBundlePlan::PrepareSpend(recipient,withdrawal,transfer_frontier.Root(),{})
        .Prove(orchard::SigningContext::Create(f.Domain(),0,{},cash,100000));
    (void)f.Mine(MempoolTransaction::FromOrchard(
        orchard::TransactionEnvelope::Create(0,{},cash,100000,exit_bundle.Bytes())));
    auto* a104=f.f.service->GetActiveTip();ASSERT_EQ(a104->height,104u);
    ASSERT_NO_FATAL_FAILURE(seen[104].Observe(f.f.db));
    ASSERT_GT(seen[104].nullifiers.size(),seen[102].nullifiers.size())<<"fixture must spend above the fork";
    ASSERT_NE(seen[104].anchors,seen[102].anchors);
    const auto baseline=CaptureOrchardForkBaseline(f.f.db,{a104,a103},*fork);
    ASSERT_TRUE(baseline.ok())<<int(baseline.status());
    EXPECT_EQ(baseline->fork_height,102u);EXPECT_EQ(baseline->fork_hash,fork->hash);
    EXPECT_EQ(baseline->state,seen[102].state);
    EXPECT_EQ(baseline->nullifiers,seen[102].nullifiers);
    EXPECT_EQ(baseline->anchors,seen[102].anchors);
    EXPECT_EQ(ComputeOrchardCommitmentSets(baseline->nullifiers,baseline->anchors),seen[102].sets);
    EXPECT_EQ(baseline->catalog.Encode(),seen[102].catalog);
    EXPECT_EQ(baseline->parent_catalog.Encode(),seen[102].parent_catalog);
    ASSERT_EQ(baseline->history.size(),103u);
    EXPECT_EQ(baseline->history.back().GetHash(),fork->hash);
    EXPECT_EQ(baseline->history.front().prev_block_hash,uint256{});
}
TEST(OrchardForkBaseline, ForkAtActivationBlockHasEmptyPredecessor) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;std::map<uint32_t,ObservedOrchardState> seen;
    f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto chain=BuildSelected(f,104,&seen);
    ASSERT_EQ(Params().orchard_activation_height,102u);
    const auto baseline=CaptureOrchardForkBaseline(f.f.db,Outgoing(chain,102),*At(chain,102));
    ASSERT_TRUE(baseline.ok())<<int(baseline.status());
    EXPECT_EQ(baseline->state,seen[102].state);
    EXPECT_EQ(baseline->nullifiers,seen[102].nullifiers);
    EXPECT_EQ(baseline->anchors,seen[102].anchors);
    EXPECT_EQ(baseline->parent_catalog.Encode(),seen[102].parent_catalog);
}
TEST(OrchardForkBaseline, LaterConnectDoesNotChangeCapturedSets) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;std::map<uint32_t,ObservedOrchardState> seen;
    f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    auto chain=BuildSelected(f,106,&seen);
    const auto baseline=CaptureOrchardForkBaseline(f.f.db,Outgoing(chain,104),*At(chain,104));
    ASSERT_TRUE(baseline.ok());const auto copy=*baseline;
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto next=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(next);
    ASSERT_TRUE(f.Submit(next->WireBytes()).connected);
    EXPECT_EQ(baseline->nullifiers,copy.nullifiers);EXPECT_EQ(baseline->anchors,copy.anchors);
    // A capture from the new tip, with the longer outgoing list, still lands on F.
    chain.push_back(f.f.service->GetActiveTip());
    const auto again=CaptureOrchardForkBaseline(f.f.db,Outgoing(chain,104),*At(chain,104));
    ASSERT_TRUE(again.ok());
    EXPECT_EQ(again->state,seen[104].state);EXPECT_EQ(again->nullifiers,seen[104].nullifiers);
    EXPECT_EQ(again->anchors,seen[104].anchors);
}
TEST(OrchardForkBaseline, RefusesUndoChainNotEndingAtFork) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto chain=BuildSelected(f,106);
    // Outgoing list skips A106: the undo chain does not start at the live tip.
    auto skipped=Outgoing(chain,104);skipped.erase(skipped.begin());
    EXPECT_EQ(CaptureOrchardForkBaseline(f.f.db,skipped,*At(chain,104)).status(),Status::Corruption);
    // Right outgoing list, wrong fork.
    EXPECT_EQ(CaptureOrchardForkBaseline(f.f.db,Outgoing(chain,104),*At(chain,103)).status(),Status::Corruption);
}
namespace {
OrchardBlockCandidate StoredOrchardBody(CanonicalPoolFixture& f,const uint256& hash) {
    const auto stored=f.f.service->getRuntimeBlockByHash(hash);
    OrchardAdmissionFixture::Require(stored.ok() && (*stored)->IsOrchardProfile());
    return (*stored)->Orchard();
}
}
TEST(OrchardForkBaseline, AuthenticatesHonestFork) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto chain=BuildSelected(f,106);
    for(uint32_t fork:{102u,104u}) {
        const auto baseline=CaptureOrchardForkBaseline(f.f.db,Outgoing(chain,fork),*At(chain,fork));
        ASSERT_TRUE(baseline.ok());
        const auto verdict=AuthenticateOrchardForkBaseline(*baseline,StoredOrchardBody(f,At(chain,fork)->hash));
        EXPECT_EQ(verdict.status,Status::Ok)<<"fork "<<fork<<" stage "<<verdict.stage;
    }
}
TEST(OrchardForkBaseline, RefusesTamperedNullifierSet) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto chain=BuildSelected(f,106);
    auto baseline=CaptureOrchardForkBaseline(f.f.db,Outgoing(chain,104),*At(chain,104));
    ASSERT_TRUE(baseline.ok());ASSERT_FALSE(baseline->nullifiers.empty());
    baseline->nullifiers.back().data[31]^=1; // same count: only the committed root can catch it
    const auto verdict=AuthenticateOrchardForkBaseline(*baseline,StoredOrchardBody(f,At(chain,104)->hash));
    EXPECT_EQ(verdict.status,Status::Corruption);EXPECT_STREQ(verdict.stage,"state-root");
}
TEST(OrchardForkBaseline, RefusesCatalogForOtherBlock) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto chain=BuildSelected(f,106);
    auto baseline=CaptureOrchardForkBaseline(f.f.db,Outgoing(chain,104),*At(chain,104));
    ASSERT_TRUE(baseline.ok());
    baseline->catalog=baseline->parent_catalog;
    const auto verdict=AuthenticateOrchardForkBaseline(*baseline,StoredOrchardBody(f,At(chain,104)->hash));
    EXPECT_EQ(verdict.status,Status::Corruption);EXPECT_STREQ(verdict.stage,"catalog-identity");
}
TEST(OrchardForkBaseline, RefusesBodyOfAnotherBlock) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto chain=BuildSelected(f,106);
    const auto baseline=CaptureOrchardForkBaseline(f.f.db,Outgoing(chain,104),*At(chain,104));
    ASSERT_TRUE(baseline.ok());
    const auto verdict=AuthenticateOrchardForkBaseline(*baseline,StoredOrchardBody(f,At(chain,105)->hash));
    EXPECT_EQ(verdict.status,Status::Corruption);EXPECT_STREQ(verdict.stage,"fork-identity");
}
struct OrchardBranchForkTestAccess {
    static bool AdoptedInitialCatalog(const OrchardBranchReplay& r){return r.initial_catalog_!=nullptr;}
    static size_t InitialCatalogBatches(const OrchardBranchReplay& r){return r.catalog_batches_;}
};
namespace {
uint64_t NowSeconds() {
    return uint64_t(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}
OrchardParentReplay::Target TargetOf(CanonicalPoolFixture& f,const BlockHeader& header,uint32_t height) {
    return {height,header.GetHash(),*f.f.db.getBlockWork(header.GetHash())};
}
}
// Re-proving the selected suffix above F from F's stored state reproduces the
// live Orchard state, commitment sets and each block's proof exactly.
TEST(OrchardBranchReplay, ForkSeededReplayProvesHonestBranch) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto chain=BuildSelected(f,106);
    const auto live=*f.f.db.getOrchardState();const auto sets=*f.f.db.getOrchardCommitmentSets(live);
    const auto baseline=CaptureOrchardForkBaseline(f.f.db,Outgoing(chain,104),*At(chain,104));
    ASSERT_TRUE(baseline.ok());
    const auto b105=StoredOrchardBody(f,At(chain,105)->hash),b106=StoredOrchardBody(f,At(chain,106)->hash);
    const char* stage=nullptr;
    auto replay=OrchardBranchReplay::FromAuthenticatedForkBaseline(*baseline,StoredOrchardBody(f,At(chain,104)->hash),
        f.f.db,TargetOf(f,b106.Header(),106),&stage);
    ASSERT_TRUE(replay)<<(stage?stage:"");
    OrchardBranchReplay::appended_bodies_for_test=0;
    replay->Append(b105,105,*f.f.db.getBlockWork(b105.Header().GetHash()),NowSeconds());
    replay->Append(b106,106,*f.f.db.getBlockWork(b106.Header().GetHash()),NowSeconds());
    replay->Finish();
    EXPECT_EQ(OrchardBranchReplay::appended_bodies_for_test.load(),2u);
    EXPECT_EQ(replay->ProvenState(),live);
    EXPECT_EQ(replay->ProvenCommitments(),sets);
    EXPECT_TRUE(replay->ProvenBlock(105,b105.Header().GetHash()).MatchesWire(b105));
    EXPECT_TRUE(replay->ProvenBlock(106,b106.Header().GetHash()).MatchesWire(b106));
    EXPECT_THROW((void)replay->ProvenBlock(104,At(chain,104)->hash),std::runtime_error);
    EXPECT_FALSE(OrchardBranchForkTestAccess::AdoptedInitialCatalog(*replay));
    EXPECT_EQ(OrchardBranchForkTestAccess::InitialCatalogBatches(*replay),0u);
}
TEST(OrchardBranchReplay, ForkSeededReplayRefusesUnauthenticatedBaseline) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto chain=BuildSelected(f,106);
    auto baseline=CaptureOrchardForkBaseline(f.f.db,Outgoing(chain,104),*At(chain,104));
    ASSERT_TRUE(baseline.ok());baseline->anchors.front().second+=1;
    const auto b106=StoredOrchardBody(f,At(chain,106)->hash);const char* stage=nullptr;
    EXPECT_FALSE(OrchardBranchReplay::FromAuthenticatedForkBaseline(*baseline,StoredOrchardBody(f,At(chain,104)->hash),
        f.f.db,TargetOf(f,b106.Header(),106),&stage));
    ASSERT_NE(stage,nullptr);EXPECT_STREQ(stage,"state-root");
}
TEST(OrchardBranchReplay, ForkSeededReplayRefusesWrongUtreexoProof) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* fork=f.f.service->GetActiveTip();const auto parent_tx=first->Transactions()[1];
    const MempoolTransaction spend(SelectionSpend(f.f,OutPoint(parent_tx.GetTxid(),0),parent_tx.OutputCoin(0,102),100000));
    ASSERT_TRUE(f.f.ingress->SubmitBody(spend,TxOrigin::INTERNAL).accepted());
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto next=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(next);
    const auto bad=OrchardBlockCandidate::DecodeExact(BranchReplayWrongProof(*next));
    const auto good=OrchardBlockCandidate::DecodeExact(next->WireBytes());
    ASSERT_TRUE(f.Submit(next->WireBytes()).connected);  // stores work for the target
    auto* tip=f.f.service->GetActiveTip();
    const auto baseline=CaptureOrchardForkBaseline(f.f.db,{tip},*fork);ASSERT_TRUE(baseline.ok());
    const auto fork_body=StoredOrchardBody(f,fork->hash);const auto target=TargetOf(f,good.Header(),103);
    const auto work=*f.f.db.getBlockWork(good.Header().GetHash());
    auto honest=OrchardBranchReplay::FromAuthenticatedForkBaseline(*baseline,fork_body,f.f.db,target);
    ASSERT_TRUE(honest);honest->Append(good,103,work,NowSeconds());honest->Finish();
    auto replay=OrchardBranchReplay::FromAuthenticatedForkBaseline(*baseline,fork_body,f.f.db,target);
    ASSERT_TRUE(replay);
    EXPECT_THROW(replay->Append(bad,103,work,NowSeconds()),std::exception);
    EXPECT_THROW(replay->Finish(),std::runtime_error);
}
// Compact and snapshot-started nodes take history from the header selector
// (as the snapshot replay does), not from stored headers back to genesis.
TEST(OrchardForkBaseline, SelectorHistoryMatchesStoredHeaders) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;
    f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto chain=BuildSelected(f,106);
    consensus::HeaderChainSelector headers;
    for(uint32_t h=0;h<=106;++h) {
        const auto hash=f.f.db.getBlockHashByHeight(int(h));ASSERT_TRUE(hash.ok());
        const auto header=f.f.db.getHeader(*hash);ASSERT_TRUE(header.ok());ASSERT_TRUE(headers.AddHeader(*header));
    }
    const auto* fork=At(chain,104);const auto outgoing=Outgoing(chain,104);
    std::vector<uint256> hashes;for(const auto* n:outgoing)hashes.push_back(n->hash);
    const auto stored=CaptureOrchardForkBaseline(f.f.db,outgoing,*fork);ASSERT_TRUE(stored.ok());
    const auto selected=CaptureOrchardForkBaseline(f.f.db,hashes,fork->height,fork->hash,
        ChainworkFromHex(fork->chainwork),&headers);
    ASSERT_TRUE(selected.ok());ASSERT_EQ(selected->history.size(),stored->history.size());
    for(size_t i=0;i<stored->history.size();++i)
        EXPECT_EQ(selected->history[i].GetHash(),stored->history[i].GetHash())<<i;
    EXPECT_EQ(selected->nullifiers,stored->nullifiers);EXPECT_EQ(selected->state,stored->state);
    // Missing ancestry in the selector refuses.
    consensus::HeaderChainSelector partial;
    EXPECT_FALSE(CaptureOrchardForkBaseline(f.f.db,hashes,fork->height,fork->hash,
        ChainworkFromHex(fork->chainwork),&partial).ok());
}
#endif
} // namespace dinero
