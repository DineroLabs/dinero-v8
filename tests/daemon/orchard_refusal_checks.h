#pragma once
#include "daemon/services/orchard_refused_blocks.h"
#ifdef DINERO_TEST_ORCHARD_ORIGIN
#include "daemon/services/orchard_refusal.h"
#endif
namespace dinero {
namespace {
uint256 RefusalHash(char digit) { return uint256::FromHexUnsafe(std::string(64, digit)); }
}
TEST(OrchardRefusedBlocks, SenderOfADamagedCopyPausesForThatBlockOnly) {
    OrchardRefusedBlocks refusals;const auto now=OrchardRefusedBlocks::Clock::now();
    const auto block=RefusalHash('1'),other=RefusalHash('2'),damaged=RefusalHash('a'),good=RefusalHash('b');
    EXPECT_FALSE(refusals.IgnoresDelivery("bad",block,damaged,now));refusals.RecordSender("bad",damaged);
    refusals.RecordDamagedCopy(block,damaged,now);
    // Nothing this peer sends for the block is read for a while, not even a
    // copy that was not seen before: it could damage each one differently.
    EXPECT_TRUE(refusals.IgnoresDelivery("bad",block,good,now));
    EXPECT_FALSE(refusals.IgnoresDelivery("bad",other,good,now));
    EXPECT_FALSE(refusals.IgnoresDelivery("clean",block,good,now));
    // Somebody else repeating the known damaged bytes is paused as well.
    EXPECT_TRUE(refusals.IgnoresDelivery("echo",block,damaged,now));
    EXPECT_TRUE(refusals.IgnoresDelivery("echo",block,good,now));
    const auto later=now+OrchardRefusedBlocks::kSenderPause;
    EXPECT_FALSE(refusals.IgnoresDelivery("bad",block,good,later));
    // A damaged copy is no verdict on the block.
    EXPECT_FALSE(refusals.IsRefused(block));EXPECT_FALSE(refusals.Any());
}
TEST(OrchardRefusedBlocks, RefusalIsCountedOnceAndCanBeForgotten) {
    OrchardRefusedBlocks refusals;const auto block=RefusalHash('1');
    EXPECT_TRUE(refusals.Refuse(block));EXPECT_FALSE(refusals.Refuse(block));
    EXPECT_EQ(refusals.Refusals(),1u);EXPECT_TRUE(refusals.IsRefused(block));EXPECT_TRUE(refusals.Any());
    EXPECT_TRUE(refusals.Forget(block));EXPECT_FALSE(refusals.Forget(block));
    EXPECT_FALSE(refusals.IsRefused(block));EXPECT_EQ(refusals.Refusals(),1u);
}
TEST(OrchardRefusedBlocks, VerdictsReachTheDownloadScheduler) {
    using consensus::ConnectBlockResult;
    EXPECT_EQ(DrainResultForOrchardDisposition(OrchardNetworkDisposition::Invalid),ConnectBlockResult::INVALID);
    EXPECT_EQ(DrainResultForOrchardDisposition(OrchardNetworkDisposition::Damaged),ConnectBlockResult::UNREADABLE_BODY);
}
#ifdef DINERO_TEST_ORCHARD_ORIGIN
namespace {
struct RefusalCopy {
    BlockHeader header;std::vector<uint8_t> bytes;
    uint256 Hash() const {return header.GetHash();}
};
// The same block around a changed coinbase: correct framing, transaction root
// and witness commitment, so that only what `change` did can be wrong with it.
RefusalCopy RefusalRebuild(const std::vector<uint8_t>& wire,const std::function<void(Transaction&)>& change,
                           const BlockHeader* parent=nullptr) {
    const auto block=OrchardBlockCandidate::DecodeExact(wire);
    OrchardAdmissionFixture::Require(block.Transactions().size()<253);
    auto coinbase=block.Transactions().front().Historical();
    const auto before=coinbase.Serialize(TxSerializationMode::WithWitness);
    OrchardAdmissionFixture::Require(std::equal(before.begin(),before.end(),wire.begin()+129));
    change(coinbase);
    std::vector<TxId> ids{coinbase.GetTxid()};
    for(size_t i=1;i<block.Transactions().size();++i)ids.push_back(block.Transactions()[i].GetTxid());
    RefusalCopy result{block.Header(),{}};
    result.header.merkle_root=consensus::ComputeTransactionMerkleRoot(ids);
    if(parent) {result.header.prev_block_hash=parent->GetHash();result.header.timestamp=parent->timestamp+60;}
    const auto prefix=result.header.SerializeForHash();const auto after=coinbase.Serialize(TxSerializationMode::WithWitness);
    result.bytes.assign(prefix.begin(),prefix.end());result.bytes.push_back(wire.at(128));
    result.bytes.insert(result.bytes.end(),after.begin(),after.end());
    result.bytes.insert(result.bytes.end(),wire.begin()+129+before.size(),wire.end());
    const auto check=OrchardBlockCandidate::DecodeExact(result.bytes);std::string error;
    OrchardAdmissionFixture::Require(check.Header().GetHash()==result.Hash() && check.CheckIdentityCommitments(true,error));
    return result;
}
void RefusalOverclaim(Transaction& coinbase) {
    auto& paid=coinbase.vout.front().value;paid=AmountUna::Una(paid.GetUna()+1);
}
// Any block for the next height. What it says is never looked at: the tests
// use it to give the block below it more work than its competitors.
RefusalCopy RefusalChild(const RefusalCopy& parent,uint32_t height) {
    return RefusalRebuild(parent.bytes,[&](Transaction& coinbase) {
        consensus::Script script;script.pushInt64(height);coinbase.vin.front().scriptSig=script.data();
    },&parent.header);
}
std::vector<uint8_t> RefusalWitness(const std::vector<uint8_t>& wire,std::vector<std::vector<uint8_t>> witness) {
    const auto copy=RefusalRebuild(wire,[&](Transaction& coinbase){coinbase.vin.front().witness=witness;});
    OrchardAdmissionFixture::Require(copy.Hash()==OrchardBlockCandidate::DecodeExact(wire).Header().GetHash());
    return copy.bytes;
}
// The daemon's own download path: headers first, then the scheduler stores the
// body and offers it to the queue. DaemonApp connects the two the same way.
struct RefusalNetworkFixture : NetworkRoutingFixture {
    std::vector<uint256> requested,offered;
    void Follow(const std::vector<BlockHeader>& chain) {
        for(const auto& block:f.blocks)OrchardAdmissionFixture::Require(headers->AddHeader(block.header));
        for(const auto& header:chain)OrchardAdmissionFixture::Require(headers->AddHeader(header));
        context.header_chain=headers;f.service->setHeaderChainSelector(headers);
        downloads=std::make_shared<consensus::BlockDownloadScheduler>(headers.get(),files.get());
        context.block_download=downloads;downloads->SetLocalTipHeight(101);
        downloads->SetSendGetDataCallback([this](const uint256& hash,uint32_t){requested.push_back(hash);});
        downloads->SetPersistBodyPositionCallback([this](const uint256& hash,const FilePosition& position) {
            return f.service->PersistStoredBodyPosition(hash,position);
        });
        downloads->SetConnectBlockBytesCallback([this](const auto& bytes,const auto& hash,uint32_t height,const auto&) {
            offered.push_back(hash);
            return DrainResultForOrchardDisposition(SubmitDownloadedOrchardBlock(f.service,owner,parallel,bytes,hash,height));
        });
        Refresh();
    }
    void Learn(const BlockHeader& header) {OrchardAdmissionFixture::Require(headers->AddHeader(header));Refresh();}
    void Refresh() {downloads->OnHeadersProcessed();for(int i=0;i<3;++i)downloads->Tick();}
    void Deliver(const std::string& peer,const std::vector<uint8_t>& bytes) {
        (void)ReceiveOrchardNetworkBlock(peer,bytes,false);for(int i=0;i<3;++i)downloads->Tick();
    }
    size_t Requests(const uint256& hash) const {return size_t(std::count(requested.begin(),requested.end(),hash));}
    bool Stored(const uint256& hash) {
        const auto row=f.db.getHeaderMetadata(hash);return row.ok() && (row->status_flags&BLOCK_HAVE_DATA);
    }
    // The verdict must not outlive the process: an upgraded node judges again.
    bool FlaggedOnDisk(const uint256& hash) {
        const auto row=f.db.getHeaderMetadata(hash);
        return row.ok() && (row->status_flags&(BLOCK_FAILED_VALID|BLOCK_FAILED_CHILD));
    }
};
}
// A block that breaks a rule leaves the next best branch free to connect, also
// when it has a child and its branch has the most work.
TEST(OrchardRefusal, InvalidBlockOnTheHeaviestBranchLetsTheGoodBlockIn) {
    RefusalNetworkFixture f;const auto good=f.Build();ASSERT_TRUE(good);const auto hash=good->Header().GetHash();
    const auto bad=RefusalRebuild(good->WireBytes(),RefusalOverclaim);const auto child=RefusalChild(bad,103);
    f.Follow({bad.header,child.header});ASSERT_GE(f.Requests(bad.Hash()),1u);
    f.Deliver("peer",bad.bytes);
    EXPECT_TRUE(f.f.service->OrchardRefusals().IsRefused(bad.Hash()));
    EXPECT_TRUE(f.f.service->IsOnRefusedOrchardBranch(child.Hash()));
    EXPECT_FALSE(f.FlaggedOnDisk(bad.Hash()));
    EXPECT_EQ(f.f.service->GetActiveTip(),f.parent);f.f.CheckUnpublished();
    f.Learn(good->Header());EXPECT_GE(f.Requests(hash),1u)<<"the good branch was never asked for";
    f.Deliver("peer",good->WireBytes());
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,hash);EXPECT_EQ(f.downloads->GetLocalTipHeight(),102u);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
// The proof appended to a block is not covered by its hash. A copy whose proof
// does not verify is replaced, and the block itself stays welcome.
TEST(OrchardRefusal, DamagedCopyIsReplacedByAGoodOne) {
    RefusalNetworkFixture f;const auto good=f.Build();ASSERT_TRUE(good);const auto hash=good->Header().GetHash();
    const auto damaged=BranchReplayWrongProof(*good);
    f.Follow({good->Header()});const auto asked=f.Requests(hash);ASSERT_GE(asked,1u);
    f.Deliver("bad",damaged);
    EXPECT_EQ(f.f.service->GetActiveTip(),f.parent);f.f.CheckUnpublished();
    EXPECT_FALSE(f.f.service->OrchardRefusals().IsRefused(hash))<<"the block itself is good";
    EXPECT_FALSE(f.downloads->HasReceivedBlock(hash));EXPECT_FALSE(f.Stored(hash));
    EXPECT_GT(f.Requests(hash),asked)<<"no second copy was asked for";
    // The same peer cannot put its copy back in place of a good one.
    f.Deliver("bad",damaged);EXPECT_FALSE(f.Stored(hash));
    f.Deliver("clean",good->WireBytes());
    ASSERT_EQ(f.f.service->GetActiveTip()->hash,hash);
    const auto stored=f.f.service->getBlockRpcSnapshot(hash);ASSERT_TRUE(stored.ok());
    EXPECT_EQ(stored->bytes,good->WireBytes());
}
// A node that stored the damaged copy before it was upgraded.
TEST(OrchardRefusal, GoodCopyTakesThePlaceOfAStoredDamagedOne) {
    RefusalNetworkFixture f;const auto good=f.Build();ASSERT_TRUE(good);const auto hash=good->Header().GetHash();
    f.Follow({good->Header()});ASSERT_TRUE(f.downloads->OnOrchardBlockReceived(BranchReplayWrongProof(*good)));
    ASSERT_TRUE(f.Stored(hash));
    const auto result=f.Submit(good->WireBytes());ASSERT_TRUE(result.connected)<<result.reason;
    const auto stored=f.f.service->getBlockRpcSnapshot(hash);ASSERT_TRUE(stored.ok());
    EXPECT_EQ(stored->bytes,good->WireBytes());
}
// Every miner puts a nonce into the witness of its coinbase, and no commitment
// covers it. It must neither save a bad block from its verdict nor bring one
// upon a good block.
TEST(OrchardRefusal, CoinbaseWitnessDecidesNothing) {
    const std::vector<std::vector<std::vector<uint8_t>>> witnesses{
        {{1,2,3,4,5,6,7,8}},{std::vector<uint8_t>(32,0)},{{0x50},std::vector<uint8_t>(500,0xac)}};
    for(const auto& witness:witnesses) {
        RefusalNetworkFixture f;const auto good=f.Build();ASSERT_TRUE(good);
        ASSERT_FALSE(good->Transactions().front().Historical().vin.front().witness.empty())
            <<"fixture: a mined block carries a coinbase witness";
        const auto bad=RefusalRebuild(good->WireBytes(),RefusalOverclaim);
        f.Follow({bad.header,good->Header()});
        const auto refused=f.Submit(RefusalWitness(bad.bytes,witness));EXPECT_FALSE(refused.connected);
        EXPECT_EQ(refused.code,BlockRejectCode::INVALID_TRANSACTION)<<refused.reason;
        EXPECT_TRUE(f.f.service->OrchardRefusals().IsRefused(bad.Hash()));
        const auto damaged=f.Submit(RefusalWitness(BranchReplayWrongProof(*good),witness));
        EXPECT_EQ(damaged.code,BlockRejectCode::DAMAGED_PROOF_COPY)<<damaged.reason;
        EXPECT_FALSE(f.f.service->OrchardRefusals().IsRefused(good->Header().GetHash()));
        const auto accepted=f.Submit(RefusalWitness(good->WireBytes(),witness));
        EXPECT_TRUE(accepted.connected)<<accepted.reason;
    }
}
// A bad block with a broken proof must not pass for a good block in a bad copy:
// it would be asked for again and again.
TEST(OrchardRefusal, InvalidBlockCannotHideBehindABrokenProof) {
    RefusalNetworkFixture f;const auto good=f.Build();ASSERT_TRUE(good);
    const auto bad=RefusalRebuild(BranchReplayWrongProof(*good),RefusalOverclaim);
    f.Follow({bad.header});const auto refused=f.Submit(bad.bytes);
    EXPECT_EQ(refused.code,BlockRejectCode::INVALID_TRANSACTION)<<refused.reason;
    EXPECT_TRUE(f.f.service->OrchardRefusals().IsRefused(bad.Hash()));
    EXPECT_TRUE(f.Submit(good->WireBytes()).connected);
}
// The root over all coins in the header is wrong; everything else is right.
TEST(OrchardRefusal, WrongForestRootIsAVerdict) {
    RefusalNetworkFixture f;const auto good=f.Build();ASSERT_TRUE(good);
    auto header=good->Header();header.utreexo_root.data[0]^=1;auto bytes=good->WireBytes();
    const auto prefix=header.SerializeForHash();std::copy(prefix.begin(),prefix.end(),bytes.begin());
    f.Follow({header});const auto refused=f.Submit(bytes);
    EXPECT_EQ(refused.code,BlockRejectCode::INVALID_UTREEXO_ROOT)<<refused.reason;
    EXPECT_TRUE(f.f.service->OrchardRefusals().IsRefused(header.GetHash()));
    EXPECT_TRUE(f.Submit(good->WireBytes()).connected);
}
namespace {
// Height 102 is connected; a heavier branch of stored blocks starts beside it.
struct RefusalBranch {
    std::shared_ptr<const OrchardMiningTemplate> first,second;
    RefusalCopy side,middle,top;
    void Build(CanonicalPoolFixture& f,const std::function<void(Transaction&)>& change) {
        f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
        ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
        first=f.Build();ASSERT_TRUE(first);
        side=RefusalRebuild(first->WireBytes(),change);middle=RefusalChild(side,103);top=RefusalChild(middle,104);
        ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
        BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
        second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    }
};
}
// The same, when the bad block comes to light only in a switch between branches:
// a stored side branch is not judged before it has the most work.
TEST(OrchardRefusal, InvalidBlockInAStoredBranchDoesNotHoldBackTheChain) {
    CanonicalPoolFixture f;RefusalBranch branch;ASSERT_NO_FATAL_FAILURE(branch.Build(f,RefusalOverclaim));
    for(const auto* copy:{&branch.side,&branch.middle,&branch.top})ASSERT_TRUE(f.Submit(copy->bytes).retained());
    // Submitting holds the chain lock, so the branch is checked by the
    // maintenance tick, as in the daemon.
    f.f.service->PumpReplayMetadataRecovery();
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,branch.first->Header().GetHash());
    EXPECT_TRUE(f.f.service->OrchardRefusals().IsRefused(branch.side.Hash()));
    const auto next=f.Submit(branch.second->WireBytes());EXPECT_TRUE(next.connected)<<next.reason;
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,branch.second->Header().GetHash());
    EXPECT_FALSE(f.Submit(branch.top.bytes).retained())<<"a block on a refused branch is not kept";
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
    // An operator can have it checked again. It is still a bad block.
    const auto refusals=f.f.service->OrchardRefusals().Refusals();std::string error;
    EXPECT_TRUE(f.f.service->ReconsiderBlock(branch.side.Hash(),error))<<error;
    EXPECT_FALSE(f.f.service->OrchardRefusals().IsRefused(branch.side.Hash()));f.f.service->ActivateBestChain();
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,branch.second->Header().GetHash());
    EXPECT_GT(f.f.service->OrchardRefusals().Refusals(),refusals);
    EXPECT_TRUE(f.f.service->OrchardRefusals().IsRefused(branch.side.Hash()));
}
// A branch this node cannot judge, here because its own disk lost a block of it:
// no verdict, but the branch may not hold back a block that can be connected.
TEST(OrchardRefusal, BranchWithoutAVerdictDoesNotHoldBackTheChain) {
    CanonicalPoolFixture f;RefusalBranch branch;ASSERT_NO_FATAL_FAILURE(branch.Build(f,RefusalOverclaim));
    for(const auto* copy:{&branch.side,&branch.middle,&branch.top})ASSERT_TRUE(f.Submit(copy->bytes).retained());
    const auto row=f.f.db.getHeaderMetadata(branch.side.Hash());ASSERT_TRUE(row.ok());
    auto lost=*row;lost.data_pos+=1;ASSERT_EQ(f.f.db.putHeaderMetadata(f.f.token,branch.side.Hash(),lost),Status::Ok);
    f.f.service->ActivateBestChain();f.f.service->ActivateBestChain();
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,branch.first->Header().GetHash());
    EXPECT_TRUE(ShieldedStateStartupTestAccess::ActivationRetryReady(*f.f.service,branch.top.Hash()))
        <<"nothing else can be connected, so there is no reason to wait";
    (void)f.Submit(branch.second->WireBytes());
    f.f.service->ActivateBestChain();f.f.service->ActivateBestChain();
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,branch.second->Header().GetHash());
    EXPECT_FALSE(f.f.service->OrchardRefusals().Any())<<"this node's fault, not the block's";
    // Readable again, the branch gets its verdict.
    ASSERT_EQ(f.f.db.putHeaderMetadata(f.f.token,branch.side.Hash(),*row),Status::Ok);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::WaitForActivationRetry(*f.f.service,branch.top.Hash()));
    f.f.service->ActivateBestChain();
    EXPECT_TRUE(f.f.service->OrchardRefusals().IsRefused(branch.side.Hash()));
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,branch.second->Header().GetHash());
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
namespace {
// The selected chain ends in a sibling of block 102. A child of the original
// 102 makes that branch the heavier one as soon as a good copy of it is there.
struct RefusalSwitch {
    std::shared_ptr<const OrchardMiningTemplate> first,second;
    BlockHeader sibling;uint256 hash;std::vector<uint8_t> damaged;
    void Build(CanonicalPoolFixture& f) {
        f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
        ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
        first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
        const auto a102=f.f.service->GetActiveTip()->hash;const auto parent_tx=first->Transactions()[1];
        const MempoolTransaction spend(SelectionSpend(f.f,OutPoint(parent_tx.GetTxid(),0),parent_tx.OutputCoin(0,102),100000));
        ASSERT_TRUE(f.f.ingress->SubmitBody(spend,TxOrigin::INTERNAL).accepted());
        BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
        second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
        hash=second->Header().GetHash();damaged=BranchReplayWrongProof(*second);
        std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a102,error))<<error;
        const auto [header,bytes]=ForkSibling(*first);ASSERT_TRUE(f.Submit(bytes).connected);sibling=header;
        ASSERT_TRUE(f.f.service->ReconsiderBlock(a102,error))<<error;
        ASSERT_EQ(f.f.service->GetActiveTip()->hash,sibling.GetHash());
    }
};
}
// A damaged copy inside a stored branch: the copy goes, the branch stays welcome.
TEST(OrchardRefusal, DamagedCopyInAStoredBranchIsFetchedAgain) {
    CanonicalPoolFixture f;RefusalSwitch branch;ASSERT_NO_FATAL_FAILURE(branch.Build(f));
    (void)f.Submit(branch.damaged);f.f.service->ActivateBestChain();
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,branch.sibling.GetHash());
    EXPECT_FALSE(f.f.service->OrchardRefusals().IsRefused(branch.hash));
    const auto row=f.f.db.getHeaderMetadata(branch.hash);ASSERT_TRUE(row.ok());
    EXPECT_EQ(row->status_flags&BLOCK_HAVE_DATA,0u)<<"the damaged copy is still there";
    (void)f.Submit(branch.second->WireBytes());f.f.service->ActivateBestChain();
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,branch.hash);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
// While another copy is on its way, the next block comes in its short form. The
// thread that hands it in reads the other copy too, so it may not be kept.
TEST(OrchardRefusal, AChildOfABlockThatIsFetchedAgainIsAnsweredAtOnce) {
    QueuedIngressFixture f;RefusalSwitch branch;ASSERT_NO_FATAL_FAILURE(branch.Build(f));
    std::vector<uint256> queued;
    f.queue->setBlockApplyCallback([&](const Block& block){queued.push_back(block.GetHash());
        return BlockAcceptResult::Accepted(block.GetHash(),104);});
    const auto hand_in=[&](const uint256& parent){Block block;block.header=branch.second->Header();block.header.prev_block_hash=parent;
        return std::make_pair(f.ingress.Submit(block,BlockOrigin::P2P),block.GetHash());};
    (void)f.Submit(branch.damaged);f.f.service->ActivateBestChain();
    ASSERT_TRUE(f.f.db.getBlockHeight(branch.hash).ok());ASSERT_FALSE(f.f.service->hasBlockByHash(branch.hash));
    const auto [early,early_hash]=hand_in(branch.hash);
    EXPECT_EQ(early.code,BlockRejectCode::MISSING_PARENT)<<early.reason;EXPECT_EQ(early.block_hash,early_hash);
    EXPECT_EQ(queued,std::vector<uint256>{});
    (void)f.Submit(branch.second->WireBytes());ASSERT_TRUE(f.f.service->hasBlockByHash(branch.hash));
    const auto [later,later_hash]=hand_in(branch.hash);
    EXPECT_TRUE(later.accepted())<<later.reason;EXPECT_EQ(queued,std::vector<uint256>{later_hash});
}
// Its parent is taken away when it is already in the queue. The acceptor keeps it
// for later, and the node goes on as soon as the good copies are there.
TEST(OrchardRefusal, AQueuedChildOfABlockThatIsFetchedAgainIsKeptForLater) {
    struct Copy {BlockHeader header;std::vector<uint8_t> bytes;
        const BlockHeader& Header()const{return header;} const std::vector<uint8_t>& WireBytes()const{return bytes;}} first,second,third;
    std::vector<uint8_t> damaged;Block child;
    {
        CanonicalPoolFixture f;RefusalSwitch branch;ASSERT_NO_FATAL_FAILURE(branch.Build(f));
        (void)f.Submit(branch.second->WireBytes());f.f.service->ActivateBestChain();
        ASSERT_EQ(f.f.service->GetActiveTip()->hash,branch.hash);
        BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
        const auto next=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(next);
        ASSERT_TRUE(f.Submit(next->WireBytes()).connected);
        const auto read=f.f.service->getBlockByHash(next->Header().GetHash());ASSERT_TRUE(read.ok());child=read.value();
        first={branch.first->Header(),branch.first->WireBytes()};second={branch.second->Header(),branch.second->WireBytes()};
        third={next->Header(),next->WireBytes()};damaged=branch.damaged;
    }
    const auto parent=second.header.GetHash();ASSERT_EQ(child.header.prev_block_hash,parent);ASSERT_EQ(child.GetHash(),third.header.GetHash());
    QueuedIngressFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));ASSERT_TRUE(f.Submit(first.bytes).connected);std::string error;
    ASSERT_TRUE(f.f.service->InvalidateBlock(first.header.GetHash(),error))<<error;
    const auto [sibling,sibling_bytes]=ForkSibling(first);ASSERT_TRUE(f.Submit(sibling_bytes).connected);
    ASSERT_TRUE(f.f.service->ReconsiderBlock(first.header.GetHash(),error))<<error;
    (void)f.Submit(damaged);f.f.service->ActivateBestChain();ASSERT_FALSE(f.f.service->hasBlockByHash(parent));
    f.queue->setBlockApplyCallback([](const Block& block){return BlockAcceptor::AcceptBlockFromPeer(block,"validation-queue");});
    auto answer=std::async(std::launch::async,[&]{return f.queue->submitAndWait(child,104,parent);});
    EXPECT_EQ(answer.wait_for(std::chrono::seconds(60)),std::future_status::ready)<<"it waits for its parent";
    f.queue->stop();const auto kept=answer.get();
    EXPECT_FALSE(kept.connected);EXPECT_TRUE(f.f.service->hasBlockByHash(child.GetHash()))<<kept.reason;
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,sibling.GetHash());
    (void)f.Submit(second.bytes);f.f.service->ActivateBestChain();
    EXPECT_FALSE(f.f.service->OrchardRefusals().IsRefused(child.GetHash()));
    (void)f.Submit(third.bytes);f.f.service->ActivateBestChain();
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,child.GetHash());
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
// The maintenance step throws the damaged copy away. As soon as the good one is
// there the next step switches: that attempt was no reason to wait.
TEST(OrchardRefusal, AGoodCopyIsTriedAtTheNextMaintenanceStep) {
    CanonicalPoolFixture f;RefusalSwitch branch;ASSERT_NO_FATAL_FAILURE(branch.Build(f));
    (void)f.Submit(branch.damaged);f.f.service->PumpReplayMetadataRecovery();
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,branch.sibling.GetHash());
    const auto row=f.f.db.getHeaderMetadata(branch.hash);ASSERT_TRUE(row.ok());
    ASSERT_EQ(row->status_flags&BLOCK_HAVE_DATA,0u)<<"the damaged copy is still there";
    (void)f.Submit(branch.second->WireBytes());
    ASSERT_EQ(f.f.service->GetActiveTip()->hash,branch.sibling.GetHash())<<"submitting may not switch, or this shows nothing";
    f.f.service->PumpReplayMetadataRecovery();
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,branch.hash);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
// The same through the download queue. A block of another branch is stored first
// and checked later, so the queue has handed it over once already.
TEST(OrchardRefusal, ReplacementForADownloadedBranchBlockIsHandedOver) {
    RefusalNetworkFixture f;RefusalSwitch branch;ASSERT_NO_FATAL_FAILURE(branch.Build(f));
    f.Follow({branch.sibling,branch.first->Header(),branch.second->Header()});
    const auto asked=f.Requests(branch.hash);ASSERT_GE(asked,1u);
    f.Deliver("clean",branch.first->WireBytes());
    f.Deliver("bad",branch.damaged);ASSERT_TRUE(f.Stored(branch.hash));
    for(int i=0;i<2;++i)f.f.service->ActivateBestChain();
    EXPECT_FALSE(f.Stored(branch.hash))<<"the damaged copy is still there";
    for(int i=0;i<3;++i)f.downloads->Tick();
    EXPECT_GT(f.Requests(branch.hash),asked)<<"no second copy was asked for";
    // A full node also finds the new copy when it next looks through the stored
    // blocks of the best header branch. Not every node can rely on that.
    f.offered.clear();f.Deliver("clean",branch.second->WireBytes());
    EXPECT_EQ(f.offered,std::vector<uint256>{branch.hash})<<"the replacement was not handed over";
    f.f.service->ActivateBestChain();
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,branch.hash);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
// A copy that was turned away unread says nothing about its sender, and must
// not take up room in the bounded list of senders.
TEST(OrchardRefusal, SenderIsRememberedOnlyForACopyThatWasTaken) {
    RefusalNetworkFixture f;const auto good=f.Build();ASSERT_TRUE(good);const auto now=OrchardRefusedBlocks::Clock::now();
    const auto digest=[](const std::vector<uint8_t>& bytes) {
        uint256 value;crypto::CSHA256().Write(bytes.data(),bytes.size()).Finalize(value.data);return value;
    };
    const auto wanted=good->Header().GetHash();const auto damaged=BranchReplayWrongProof(*good);
    const auto other=RefusalRebuild(good->WireBytes(),RefusalOverclaim);auto& refusals=f.f.service->OrchardRefusals();
    f.Follow({good->Header()});
    f.Deliver("unasked",other.bytes);refusals.RecordDamagedCopy(other.Hash(),digest(other.bytes),now);
    EXPECT_FALSE(refusals.IgnoresDelivery("unasked",other.Hash(),RefusalHash('b'),now));
    f.Deliver("asked",damaged);
    EXPECT_TRUE(refusals.IgnoresDelivery("asked",wanted,RefusalHash('b'),now));
}
// Blame needs a positive reason. Whatever can come from this node itself, or
// from a clock, must leave the block alone.
TEST(OrchardRefusal, OnlyRulesOfTheBlockBlameTheBlock) {
    using namespace consensus;
    CanonicalPoolFixture f;const auto built=f.Build();ASSERT_TRUE(built);
    const auto block=OrchardBlockCandidate::DecodeExact(built->WireBytes());
    const auto classify=[&](const auto& error){return ClassifyOrchardRefusal(std::make_exception_ptr(error),block);};
    EXPECT_EQ(classify(OrchardBlockCoinError(OrchardBlockCoinErrorCode::Reward)),OrchardRefusal::Invalid);
    EXPECT_EQ(classify(OrchardBlockCoinError(OrchardBlockCoinErrorCode::MissingCoin)),OrchardRefusal::Invalid);
    EXPECT_EQ(classify(OrchardResourceError(OrchardResourceErrorCode::Actions)),OrchardRefusal::Invalid);
    EXPECT_EQ(classify(OrchardStateError(OrchardStateErrorCode::PoolBalance)),OrchardRefusal::Invalid);
    EXPECT_EQ(classify(OrchardStateError(OrchardStateErrorCode::StateCommitment)),OrchardRefusal::Invalid);
    EXPECT_EQ(classify(OrchardCandidateCoinError(OrchardCandidateCoinErrorCode::Proof)),OrchardRefusal::DamagedCopy);
    EXPECT_EQ(classify(OrchardCandidateCoinError(OrchardCandidateCoinErrorCode::Metadata)),OrchardRefusal::DamagedCopy);
    EXPECT_EQ(classify(OrchardForestError(OrchardForestErrorCode::Proof)),OrchardRefusal::DamagedCopy);
    EXPECT_EQ(classify(OrchardHeaderError(OrchardHeaderErrorCode::TimeTooNew)),OrchardRefusal::Local);
    EXPECT_EQ(classify(OrchardStateError(OrchardStateErrorCode::ParentState)),OrchardRefusal::Local);
    EXPECT_EQ(classify(OrchardBlockCoinError(OrchardBlockCoinErrorCode::Context)),OrchardRefusal::Local);
    EXPECT_EQ(classify(OrchardCoinLookupError(Status::Corruption)),OrchardRefusal::Local);
    EXPECT_EQ(classify(OrchardStateLookupError(Status::Internal,"test")),OrchardRefusal::Local);
    EXPECT_EQ(classify(std::runtime_error("disk")),OrchardRefusal::Local);
    EXPECT_EQ(classify(std::bad_alloc()),OrchardRefusal::Local);
    // A gap in this node's headers looks the same as a lock that has not expired
    // yet, unless the lookup itself speaks up.
    Transaction locked;locked.version=2;locked.vin.resize(1);locked.vin[0].sequence=(1U<<22)|1U;std::string error;
    const OrchardBranchMtpLookup gap=[](uint32_t)->std::optional<uint64_t>{return {};};
    EXPECT_FALSE(CheckContextualLocks(locked,102,1,{50},gap,error));
    try {(void)CheckContextualLocks(locked,102,1,{50},RequireMedianTime(gap),error);ADD_FAILURE();}
    catch(...) {EXPECT_EQ(ClassifyOrchardRefusal(std::current_exception(),block),OrchardRefusal::Local);}
    // Local data that does not decode looks the same as a malformed block...
    EXPECT_EQ(classify(std::invalid_argument("damaged row")),OrchardRefusal::Local);
    // ...except in the stage that reads nothing but the block.
    try {OrchardContentStage([]()->int{throw std::invalid_argument("malformed");});ADD_FAILURE();}
    catch(...) {EXPECT_EQ(ClassifyOrchardRefusal(std::current_exception(),block),OrchardRefusal::Invalid);}
}
// The pool can only pay out what its recorded balance allows, so that record has
// to be right. Make it one unit too small, in the state and in the undo record
// alike: the node must notice before it judges a payout, and stop.
TEST(OrchardRefusal, WrongPoolBalanceStopsTheNode) {
    using Rows=ChainDBTransactionReadTestPeer;
    OrchardCycleFixture f;const auto owner=orchard::WalletKeys::FromSeed(std::array<uint8_t,64>{57},0);
    const auto [shield,shield_bundle]=f.Shield(owner);(void)f.Mine(shield);
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto quiet=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(quiet);
    ASSERT_EQ(quiet->Transactions().size(),1u);ASSERT_TRUE(f.Submit(quiet->WireBytes()).connected);
    const auto parent=f.f.service->GetActiveTip()->hash;
    const auto empty=orchard::OrchardFrontier::Empty();const auto leaves=CycleCommitments(shield_bundle.Authorization());
    auto [note,index]=CycleReceive(owner,shield_bundle.Authorization());ASSERT_EQ(note.Facts().amount,500000u);
    const auto witness=orchard::WalletWitness::ForAppendedLeaf(empty,leaves,index);
    const std::vector<orchard::WalletSpendInput> spend{{note,witness}};
    const std::vector<orchard::TransparentOutput> cash{{400000,f.f.script}};
    const auto bundle=orchard::WalletBundlePlan::PrepareSpend(owner,spend,empty.Append(leaves).Root(),{})
        .Prove(orchard::SigningContext::Create(f.Domain(),0,{},cash,100000));
    const auto payout=MempoolTransaction::FromOrchard(orchard::TransactionEnvelope::Create(0,{},cash,100000,bundle.Bytes()));
    const auto block=f.Mine(payout);const auto hash=block->Orchard().Header().GetHash();
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,f.f.service->GetActiveTip()));
    ASSERT_EQ(f.f.service->GetActiveTip()->hash,parent);
    const auto undo_key=std::string("O1U")+std::string(reinterpret_cast<const char*>(parent.data),32);
    const auto state=Rows::HandoffOrchardRow(f.f.db,"O1S"),undo=Rows::HandoffOrchardRow(f.f.db,undo_key);
    // The balance follows magic, height, block hash and anchor in each state.
    // An undo record is the state before and after, each behind its length.
    const auto lower=[](std::string row,size_t start) {
        for(size_t i=0;i<8;++i)row[start+72+i]=char(uint64_t{499999}>>(8*i));
        return row;
    };
    const auto after=undo.find(state);ASSERT_NE(after,std::string::npos);ASSERT_GT(after,8u+72u);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
    ASSERT_FALSE(f.f.service->IsInSafeMode());
    const auto low_state=lower(state,0);
    Rows::HandoffPutOrchardRow(f.f.db,f.f.token,"O1S",low_state);
    Rows::HandoffPutOrchardRow(f.f.db,f.f.token,undo_key,lower(lower(undo,8),after));
    ASSERT_TRUE(f.f.db.getOrchardState().ok());ASSERT_EQ(f.f.db.getOrchardState()->pool_balance,499999u);
    EXPECT_FALSE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
    EXPECT_TRUE(f.f.service->IsInSafeMode());
    EXPECT_FALSE(f.f.ingress->SubmitBody(payout,TxOrigin::INTERNAL).accepted());
    EXPECT_FALSE(f.Submit(block->Orchard().WireBytes()).connected);
    // The fault is in this node, so the block is not to blame.
    EXPECT_FALSE(f.f.service->OrchardRefusals().IsRefused(hash));
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,parent);
    EXPECT_EQ(Rows::HandoffOrchardRow(f.f.db,"O1S"),low_state);
    EXPECT_EQ(f.f.db.getCoin(payout.GetTxid().AsUint256(),0).status(),Status::NotFound);
    EXPECT_EQ(f.f.db.getOrchardNullifierOwner(CycleHash(note.Facts().nullifier)).status(),Status::NotFound);
}
#endif
} // namespace dinero
