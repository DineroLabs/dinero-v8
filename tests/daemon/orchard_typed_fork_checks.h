#include "consensus/active_chain_ancestry.h"
#include "daemon/services/orchard_branch_replay.h"
#include "rocksdb/perf_context.h"
#include "rocksdb/perf_level.h"
#include <condition_variable>
#include <optional>
#include <thread>
#pragma once
namespace dinero {
#ifdef DINERO_TEST_ORCHARD_ORIGIN
struct OrchardActivationParentTestAccess {
    std::unique_ptr<ChainstateService::ActivationParentPlan> request;
    bool Capture(ChainstateService& service) {
        service.ActivateBestChainPass(nullptr,request,true,nullptr);
        return bool(request);
    }
    bool Complete(ChainstateService& service) {
        return request && service.CompleteActivationParentPlan(*request);
    }
    static uint64_t ParentCacheHits(const ChainstateService& service) {
        return service.activation_parent_cache_hits_.load();
    }
    static uint64_t ParentReplays(const ChainstateService& service) {
        return service.activation_parent_replays_.load();
    }
    static bool HasParentCache(ChainstateService& service) {return service.HasActivationParentCache();}
    static void ResetParentCache(ChainstateService& service) {service.ResetActivationParentCache();}
    uint256 BestHash() const { return std::get<0>(request->snapshot.best); }
    bool UsesForkBase() const {return request && ChainstateService::PlanUsesForkBase(*request);}
    static bool ForkPathRefused(const ChainstateService& service,const uint256& fork,const uint256& best,const uint256& active) {
        return service.ForkPathRefused(fork,best,active);
    }
    static bool UsesForkBase(const ChainstateService::ActivationParentPlan& plan) {return ChainstateService::PlanUsesForkBase(plan);}
    bool BestRecordUnchanged(const CBlockIndex& index) const {
        return ChainstateService::ActivationParentPlan::Capture(index)==request->snapshot.best;
    }
    void Apply(ChainstateService& service) {
        std::unique_ptr<ChainstateService::ActivationParentPlan> unused;
        service.ActivateBestChainPass(request.get(),unused,false,nullptr);
    }
    // Stands for a detached preparation still running on another thread:
    // root activation passes started by block ingress must not run their own.
    static std::unique_lock<std::mutex> HoldPreparation(ChainstateService& service) {
        return std::unique_lock<std::mutex>(service.activation_prepare_mutex_);
    }
};
namespace {
struct TypedForkNotices final:RuntimeBlockNotifications {
    struct Event {uint256 hash;uint32_t height;RuntimeBlockDirection direction;};
    std::array<Event,128> events{};size_t event_count=0;
    std::array<std::shared_ptr<const RuntimeReorgPlan>,8> plans{};
    std::array<RuntimeReorgProgress,8> progress{};size_t plan_count=0;
    bool measure_reads=false;std::optional<uint64_t> first_prepare_gets;
    struct Block final:PreparedRuntimeBlockNotifications {
        TypedForkNotices& owner;Event event;
        Block(TypedForkNotices& value,Event next):owner(value),event(next){}
        void PublishAfterCommit()noexcept override{owner.events[owner.event_count++]=event;}
    };
    struct Plan final:PreparedRuntimeReorgNotifications {
        TypedForkNotices& owner;size_t index;
        Plan(TypedForkNotices& value,size_t slot):owner(value),index(slot){}
        void Finish(RuntimeReorgProgress value)noexcept override{owner.progress[index]=value;}
    };
    std::unique_ptr<PreparedRuntimeBlockNotifications> Prepare(
        const RuntimeBlockBody& body,uint32_t height,RuntimeBlockDirection direction)override {
        OrchardAdmissionFixture::Require(body.IsOrchardProfile() && height>=102 && event_count<events.size());
        if(measure_reads && !first_prepare_gets)first_prepare_gets=rocksdb::get_perf_context()->get_from_memtable_count;
        return std::make_unique<Block>(*this,Event{body.Orchard().Header().GetHash(),height,direction});
    }
    std::unique_ptr<PreparedRuntimeReorgNotifications> PrepareReorg(std::shared_ptr<const RuntimeReorgPlan> plan)override {
        OrchardAdmissionFixture::Require(bool(plan) && plan_count<plans.size());
        const auto slot=plan_count;auto prepared=std::make_unique<Plan>(*this,slot);
        plans[slot]=std::move(plan);++plan_count;return prepared;
    }
};
}
TEST(OrchardTypedFork, RetainedSuccessorsShareSelectedBoundaryProofBeforeFullBranchValidation) {
    CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* a102=f.f.service->GetActiveTip();
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    ASSERT_TRUE(f.Submit(second->WireBytes()).connected);auto* a103=f.f.service->GetActiveTip();
    ASSERT_EQ(a103->height,103u);
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a102->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),f.parent);
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a102->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),f.parent);
    auto shared=f.f.service->PrepareSelectedOrchardParent();ASSERT_TRUE(shared);
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan));
    EXPECT_EQ(ShieldedStateStartupTestAccess::ActivationParentRecord(plan),&shared->Record());
    struct RestorePerf {rocksdb::PerfLevel before=rocksdb::GetPerfLevel();~RestorePerf(){rocksdb::SetPerfLevel(before);}} restore_perf;
    rocksdb::SetPerfLevel(rocksdb::PerfLevel::kEnableCount);rocksdb::get_perf_context()->Reset();
    observer->measure_reads=true;
    ShieldedStateStartupTestAccess::ApplyActivationPlan(*f.f.service,plan);
    ASSERT_TRUE(observer->first_prepare_gets);
    const auto gets=*observer->first_prepare_gets;
    std::cout<<"Selected forward activation precommit memtable gets: "<<gets<<'\n';
    // Measure actual database work, not elapsed time. Re-reading header, work
    // and height for every old block alone exceeds this bound. The detached
    // canonical audit and all final live/durable checks remain required.
    EXPECT_LT(gets,3*f.f.blocks.size());
    // The first boundary is committed alone so a queued descendant cannot
    // change its selected-parent preparation. Its normal extension follows.
    EXPECT_EQ(f.f.service->GetActiveTip(),a102);
    f.f.service->ActivateBestChain();
    EXPECT_EQ(f.f.service->GetActiveTip(),a103);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
    const auto first_stored=ReadRuntimeBlockUnderLock(f.f.db,f.files.get(),a102->hash,102);
    const auto second_stored=ReadRuntimeBlockUnderLock(f.f.db,f.files.get(),a103->hash,103);
    ASSERT_TRUE(first_stored.ok());ASSERT_TRUE(second_stored.ok());
    EXPECT_EQ(first_stored->Orchard().WireBytes(),first->WireBytes());
    EXPECT_EQ(second_stored->Orchard().WireBytes(),second->WireBytes());
}
TEST(OrchardTypedFork, HeavierRetainedBranchUsesActualUndoAndCanonicalReconnection) {
    CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);
    // Historical fixture bodies were independently replayed into its coin
    // state, but the runtime archival reader also requires actual flatfiles.
    // Record only real writeBlock positions; preserve all existing flags and
    // never create historical undo that this fixture did not execute.
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        for(uint32_t height=0;height<f.f.blocks.size();++height) {
            const auto& body=f.f.blocks[height];const auto hash=body.GetHash();
            auto* index=dinero::FindBlockIndex(hash);ASSERT_NE(index,nullptr);
            const auto position=f.files->writeBlock(hash,body);ASSERT_TRUE(position.ok());
            CBlockIndex recorded=*index;recorded.file_number=position->file_number;
            recorded.data_pos=position->offset;recorded.data_size=position->size;
            rocksdb::WriteBatch batch;
            ASSERT_EQ(f.f.db.updateBlockIndex(f.f.token,&recorded,&batch),Status::Ok);
            ASSERT_EQ(f.f.db.writeBatch(f.f.token,std::move(batch),true),Status::Ok);
            index->file_number=recorded.file_number;index->data_pos=recorded.data_pos;
            index->data_size=recorded.data_size;
            const auto stored=ReadRuntimeBlockUnderLock(f.f.db,f.files.get(),hash,height);
            ASSERT_TRUE(stored.ok());ASSERT_FALSE(stored->IsOrchardProfile());
            EXPECT_EQ(stored->Historical().Serialize(),body.Serialize());
        }
    }
    // End actual historical flatfile fixture setup.
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* a102=f.f.service->GetActiveTip();ASSERT_EQ(a102->height,102u);
    const auto parent_body=first->Transactions()[1];
    const MempoolTransaction spend(SelectionSpend(f.f,OutPoint(parent_body.GetTxid(),0),
                                                  parent_body.OutputCoin(0,102),100000));
    ASSERT_TRUE(f.f.ingress->SubmitBody(spend,TxOrigin::INTERNAL).accepted());
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    ASSERT_EQ(second->Height(),103u);ASSERT_EQ(second->Transactions().size(),2u);
    ASSERT_TRUE(f.Submit(second->WireBytes()).connected);auto* a103=f.f.service->GetActiveTip();
    ASSERT_EQ(a103->pprev,a102);EXPECT_EQ(f.f.ingress->mempool().size(),0u);
    const auto original=f.f.db.getOrchardState();ASSERT_TRUE(original.ok());
    for(auto* node:{a102,a103}) {
        const auto meta=f.f.db.getHeaderMetadata(node->hash);ASSERT_TRUE(meta.ok());
        EXPECT_NE(meta->status_flags&BLOCK_HAVE_UNDO,0u);EXPECT_GT(meta->undo_size,0u);
    }
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a102->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),f.parent);ASSERT_EQ(observer->plan_count,1u);
    EXPECT_TRUE(observer->progress[0].complete);EXPECT_EQ(observer->progress[0].disconnected,2u);
    EXPECT_EQ(observer->progress[0].connected,0u);f.f.CheckUnpublished();
    const auto [bheader,bbytes]=ForkSibling(*first);
    ASSERT_TRUE(f.Submit(bbytes).connected);auto* b102=f.f.service->GetActiveTip();
    ASSERT_EQ(b102->hash,bheader.GetHash());ASSERT_NE(b102,a102);ASSERT_EQ(b102->pprev,f.parent);
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a102->hash,error))<<error;
    // Reconsider runs ABC under its real selected owner; expensive parent replay
    // is deferred until the actual root maintenance call below.
    EXPECT_EQ(f.f.service->GetActiveTip(),b102);
    const auto retained=f.Submit(second->WireBytes());ASSERT_TRUE(retained.retained())<<retained.reason;
    EXPECT_FALSE(retained.connected);EXPECT_EQ(f.f.service->GetActiveTip(),b102);
    const auto before=observer->event_count;
    f.f.service->PumpReplayMetadataRecovery();
    ASSERT_EQ(f.f.service->GetActiveTip(),a103);EXPECT_EQ(observer->event_count,before+3);
    ASSERT_EQ(observer->plan_count,2u);EXPECT_TRUE(observer->progress[1].complete);
    EXPECT_EQ(observer->progress[1].disconnected,1u);EXPECT_EQ(observer->progress[1].connected,2u);
    const auto& plan=*observer->plans[1];ASSERT_EQ(plan.disconnect.size(),1u);ASSERT_EQ(plan.connect.size(),2u);
    EXPECT_EQ(plan.disconnect[0].hash,b102->hash);EXPECT_EQ(plan.connect[0].hash,a102->hash);
    EXPECT_EQ(plan.connect[1].hash,a103->hash);
    EXPECT_EQ(plan.disconnect[0].body.Orchard().WireBytes(),bbytes);
    EXPECT_EQ(plan.connect[0].body.Orchard().WireBytes(),first->WireBytes());
    EXPECT_EQ(plan.connect[1].body.Orchard().WireBytes(),second->WireBytes());
    EXPECT_EQ(observer->events[before].hash,b102->hash);EXPECT_EQ(observer->events[before].direction,RuntimeBlockDirection::Disconnect);
    EXPECT_EQ(observer->events[before+1].hash,a102->hash);EXPECT_EQ(observer->events[before+1].direction,RuntimeBlockDirection::Connect);
    EXPECT_EQ(observer->events[before+2].hash,a103->hash);EXPECT_EQ(observer->events[before+2].direction,RuntimeBlockDirection::Connect);
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        const auto first_intent=ReadRuntimeReorgIntentUnderLock(f.f.db);ASSERT_TRUE(first_intent);
        const auto fork_intent=ReadRuntimeReorgIntentUnderLock(f.f.db,first_intent->cursor);ASSERT_TRUE(fork_intent);
        EXPECT_EQ(fork_intent->plan->disconnect.front().hash,b102->hash);
        EXPECT_EQ(fork_intent->plan->connect.back().hash,a103->hash);
        EXPECT_FALSE(ReadRuntimeReorgIntentUnderLock(f.f.db,fork_intent->cursor));
    }
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
    std::string alignment;EXPECT_TRUE(f.f.service->IsCanonicalStateAligned(&alignment))<<alignment;
    EXPECT_EQ(f.f.db.getOrchardState()->pool_balance,original->pool_balance);
    EXPECT_EQ(f.f.ingress->mempool().size(),0u);EXPECT_EQ(f.f.ingress->mempool().getStats().last_connected_height,103u);
    f.f.db.close();ASSERT_EQ(f.f.db.init(f.f.path),Status::Ok);
    const auto retry=f.Submit(second->WireBytes());EXPECT_TRUE(retry.connected);EXPECT_EQ(observer->event_count,before+3);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
// The alarm goes off while the chain lock is held. The miner may be waiting for
// that lock, so an alarm that waits for the miner would hang the node for good.
TEST(OrchardTypedFork, DeepReorgAlarmDoesNotWaitForTheMiner) {
    CanonicalPoolFixture f;const auto service=f.f.service;
    std::atomic<bool> miner_waits{false};std::atomic<unsigned> attempts{0};
    f.context.block_assembler=std::make_unique<BlockAssembler>(&f.f.db);
    f.context.block_assembler->SetChainstateReadGuardFactory([&]()->std::unique_ptr<BlockAssembler::ChainstateReadGuard> {
        ++attempts;miner_waits=true;
        const auto chain=service->AcquireBlockIngressActivationLock();
        return {};  // no work: this test is about the wait, not the block
    });
    // The alarm finds the miner through the running node's context.
    ASSERT_EQ(DaemonContext::instance(),&f.context);
    f.context.mining=std::make_shared<MiningService>();ASSERT_TRUE(f.context.mining->Init(f.context));
    auto& miner=f.context.mining->getMiningManager();
    std::future<void> alarm;bool returned=false;
    {
        const auto chain=service->AcquireBlockIngressActivationLock();
        ASSERT_TRUE(miner.startMining(1));
        for(int i=0;i<1000 && !miner_waits;++i)std::this_thread::sleep_for(std::chrono::milliseconds(10));
        EXPECT_TRUE(miner_waits);
        alarm=std::async(std::launch::async,[&]{service->EnterDeepReorgSafeMode("fixture deep reorg");});
        returned=alarm.wait_for(std::chrono::seconds(10))==std::future_status::ready;
    }   // releasing the lock lets a waiting alarm finish, so a failure cannot hang
    alarm.get();
    EXPECT_TRUE(returned)<<"the alarm waited for a miner that waits for the chain lock";
    EXPECT_TRUE(service->IsInSafeMode());
    // The miner then stops asking for work by itself.
    std::this_thread::sleep_for(std::chrono::seconds(2));const unsigned settled=attempts;
    std::this_thread::sleep_for(std::chrono::seconds(2));EXPECT_EQ(attempts,settled);
    miner.stopMining();service->ExitSafeMode();
    f.context.mining.reset();MiningSafetyGates::SetContext(nullptr);
}

// A deep reorg raises safe mode to pause mining. That alarm must not stop the
// switch that raised it, nor the blocks after it; a real fault still must.
TEST(OrchardTypedFork, DeepReorgAlarmPausesMiningButKeepsFollowingTheChain) {
    CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        for(uint32_t height=0;height<f.f.blocks.size();++height) {
            const auto& body=f.f.blocks[height];const auto hash=body.GetHash();
            auto* index=dinero::FindBlockIndex(hash);ASSERT_NE(index,nullptr);
            const auto position=f.files->writeBlock(hash,body);ASSERT_TRUE(position.ok());
            CBlockIndex recorded=*index;recorded.file_number=position->file_number;
            recorded.data_pos=position->offset;recorded.data_size=position->size;
            rocksdb::WriteBatch batch;
            ASSERT_EQ(f.f.db.updateBlockIndex(f.f.token,&recorded,&batch),Status::Ok);
            ASSERT_EQ(f.f.db.writeBatch(f.f.token,std::move(batch),true),Status::Ok);
            index->file_number=recorded.file_number;index->data_pos=recorded.data_pos;
            index->data_size=recorded.data_size;
        }
    }
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* a102=f.f.service->GetActiveTip();ASSERT_EQ(a102->height,102u);
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    ASSERT_TRUE(f.Submit(second->WireBytes()).connected);auto* a103=f.f.service->GetActiveTip();
    ASSERT_EQ(a103->height,103u);
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a102->hash,error))<<error;
    ASSERT_TRUE(f.Submit(ForkSibling(*first).second).connected);auto* b102=f.f.service->GetActiveTip();
    ASSERT_NE(b102,a102);ASSERT_EQ(b102->height,102u);
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a102->hash,error))<<error;
    ASSERT_TRUE(f.Submit(second->WireBytes()).retained());
    ASSERT_EQ(f.f.service->GetActiveTip(),b102);ASSERT_FALSE(f.f.service->IsInSafeMode());

    struct Threshold {
        Threshold() {ChainstateService::test_deep_reorg_threshold=1;}
        ~Threshold() {ChainstateService::test_deep_reorg_threshold=0;}
    } threshold;
    f.f.service->PumpReplayMetadataRecovery();
    EXPECT_TRUE(f.f.service->IsInSafeMode());
    EXPECT_NE(f.f.service->GetSafeModeReason().find("Deep reorg"),std::string::npos);
    ASSERT_EQ(f.f.service->GetActiveTip(),a103);
    // No new work while the alarm is up; a block from elsewhere still connects.
    EXPECT_THROW(assembler.CreateOrchardBlock(OrchardMiningPayout),std::runtime_error);
    f.f.service->ExitSafeMode();
    const auto third=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(third);
    f.f.service->EnterDeepReorgSafeMode("fixture deep reorg");
    ASSERT_TRUE(f.Submit(third->WireBytes()).connected);
    auto* a104=f.f.service->GetActiveTip();ASSERT_EQ(a104->height,104u);
    EXPECT_TRUE(f.f.service->IsInSafeMode());

    // A fault found while the alarm is up takes over and does stop the chain.
    f.f.service->EnterSafeMode("fixture fault");
    EXPECT_EQ(f.f.service->GetSafeModeReason(),"fixture fault");
    (void)f.f.service->InvalidateBlock(a104->hash,error);
    EXPECT_EQ(f.f.service->GetActiveTip(),a104);
    f.f.service->ExitSafeMode();
    EXPECT_FALSE(f.f.service->IsInSafeMode());EXPECT_TRUE(f.f.service->GetSafeModeReason().empty());
}
TEST(OrchardTypedFork, InvalidatedParentRefusesUnseenChildBeforeStorage) {
    CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);
    // Historical fixture bodies were independently replayed into its coin
    // state, but the runtime archival reader also requires actual flatfiles.
    // Record only real writeBlock positions; preserve all existing flags and
    // never create historical undo that this fixture did not execute.
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        for(uint32_t height=0;height<f.f.blocks.size();++height) {
            const auto& body=f.f.blocks[height];const auto hash=body.GetHash();
            auto* index=dinero::FindBlockIndex(hash);ASSERT_NE(index,nullptr);
            const auto position=f.files->writeBlock(hash,body);ASSERT_TRUE(position.ok());
            CBlockIndex recorded=*index;recorded.file_number=position->file_number;
            recorded.data_pos=position->offset;recorded.data_size=position->size;
            rocksdb::WriteBatch batch;
            ASSERT_EQ(f.f.db.updateBlockIndex(f.f.token,&recorded,&batch),Status::Ok);
            ASSERT_EQ(f.f.db.writeBatch(f.f.token,std::move(batch),true),Status::Ok);
            index->file_number=recorded.file_number;index->data_pos=recorded.data_pos;
            index->data_size=recorded.data_size;
            const auto stored=ReadRuntimeBlockUnderLock(f.f.db,f.files.get(),hash,height);
            ASSERT_TRUE(stored.ok());ASSERT_FALSE(stored->IsOrchardProfile());
            EXPECT_EQ(stored->Historical().Serialize(),body.Serialize());
        }
    }
    // End actual historical flatfile fixture setup.
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* parent=f.f.service->GetActiveTip();ASSERT_EQ(parent->height,102u);
    const auto parent_body=first->Transactions()[1];
    const MempoolTransaction spend(SelectionSpend(f.f,OutPoint(parent_body.GetTxid(),0),
                                                  parent_body.OutputCoin(0,102),100000));
    ASSERT_TRUE(f.f.ingress->SubmitBody(spend,TxOrigin::INTERNAL).accepted());
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto child=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(child);
    ASSERT_EQ(child->Height(),103u);ASSERT_EQ(child->Transactions().size(),2u);
    const auto hash=child->Header().GetHash();
    ASSERT_EQ(dinero::FindBlockIndex(hash),nullptr);
    ASSERT_EQ(f.f.db.getHeader(hash).status(),Status::NotFound);
    // This child has never entered the graph. The operator invalidates its
    // actual canonical parent using the real disconnect/undo owner.
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(parent->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),f.parent);
    ASSERT_NE(parent->status&BLOCK_FAILED_VALID,0u);
    const auto before=f.f.db.getHeaderMetadata(parent->hash);ASSERT_TRUE(before.ok());
    ASSERT_NE(before->status_flags&BLOCK_FAILED_VALID,0u);
    const auto snapshot=[&] {
        std::map<std::string,uintmax_t> sizes;
        for(const auto& entry:std::filesystem::recursive_directory_iterator(f.f.path/"flatfiles"))
            if(entry.is_regular_file())sizes.emplace(entry.path().string(),entry.file_size());
        return sizes;
    };
    const auto sizes=snapshot();const auto events=observer->event_count;const auto plans=observer->plan_count;
    for(unsigned attempt=0;attempt<2;++attempt) {
        const auto result=f.Submit(child->WireBytes());EXPECT_TRUE(result.rejected());
        EXPECT_FALSE(result.retained());EXPECT_FALSE(result.connected);EXPECT_FALSE(result.relayed);
        EXPECT_EQ(result.reason,"Orchard parent header owner unavailable");
        EXPECT_EQ(dinero::FindBlockIndex(hash),nullptr);
        EXPECT_EQ(f.f.db.getHeader(hash).status(),Status::NotFound);
        EXPECT_EQ(f.f.db.getHeaderMetadata(hash).status(),Status::NotFound);
        EXPECT_EQ(f.f.db.getBlockHeight(hash).status(),Status::NotFound);
        EXPECT_EQ(f.f.db.getBlockWork(hash).status(),Status::NotFound);
        EXPECT_EQ(snapshot(),sizes);
        EXPECT_EQ(f.f.service->GetActiveTip(),f.parent);
        EXPECT_EQ(observer->event_count,events);EXPECT_EQ(observer->plan_count,plans);
        const auto after=f.f.db.getHeaderMetadata(parent->hash);ASSERT_TRUE(after.ok());
        EXPECT_EQ(after->status_flags,before->status_flags);EXPECT_EQ(after->data_pos,before->data_pos);
        EXPECT_EQ(after->undo_pos,before->undo_pos);
    }
}
TEST(OrchardTypedFork, HeaderSelectedSchedulerRetainsThenAcknowledgesActualFork) {
    NetworkRoutingFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);
    // Historical fixture bodies were independently replayed into its coin
    // state, but the runtime archival reader also requires actual flatfiles.
    // Record only real writeBlock positions; preserve all existing flags and
    // never create historical undo that this fixture did not execute.
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        for(uint32_t height=0;height<f.f.blocks.size();++height) {
            const auto& body=f.f.blocks[height];const auto hash=body.GetHash();
            auto* index=dinero::FindBlockIndex(hash);ASSERT_NE(index,nullptr);
            const auto position=f.files->writeBlock(hash,body);ASSERT_TRUE(position.ok());
            CBlockIndex recorded=*index;recorded.file_number=position->file_number;
            recorded.data_pos=position->offset;recorded.data_size=position->size;
            rocksdb::WriteBatch batch;
            ASSERT_EQ(f.f.db.updateBlockIndex(f.f.token,&recorded,&batch),Status::Ok);
            ASSERT_EQ(f.f.db.writeBatch(f.f.token,std::move(batch),true),Status::Ok);
            index->file_number=recorded.file_number;index->data_pos=recorded.data_pos;
            index->data_size=recorded.data_size;
            const auto stored=ReadRuntimeBlockUnderLock(f.f.db,f.files.get(),hash,height);
            ASSERT_TRUE(stored.ok());ASSERT_FALSE(stored->IsOrchardProfile());
            EXPECT_EQ(stored->Historical().Serialize(),body.Serialize());
        }
    }
    // End actual historical flatfile fixture setup.
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* a102=f.f.service->GetActiveTip();ASSERT_EQ(a102->height,102u);
    const auto parent_body=first->Transactions()[1];
    const MempoolTransaction spend(SelectionSpend(f.f,OutPoint(parent_body.GetTxid(),0),
                                                  parent_body.OutputCoin(0,102),100000));
    ASSERT_TRUE(f.f.ingress->SubmitBody(spend,TxOrigin::INTERNAL).accepted());
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    ASSERT_EQ(second->Height(),103u);ASSERT_EQ(second->Transactions().size(),2u);
    ASSERT_TRUE(f.Submit(second->WireBytes()).connected);auto* a103=f.f.service->GetActiveTip();
    ASSERT_EQ(a103->pprev,a102);EXPECT_EQ(f.f.ingress->mempool().size(),0u);
    const auto original=f.f.db.getOrchardState();ASSERT_TRUE(original.ok());
    for(auto* node:{a102,a103}) {
        const auto meta=f.f.db.getHeaderMetadata(node->hash);ASSERT_TRUE(meta.ok());
        EXPECT_NE(meta->status_flags&BLOCK_HAVE_UNDO,0u);EXPECT_GT(meta->undo_size,0u);
    }
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a102->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),f.parent);ASSERT_EQ(observer->plan_count,1u);
    EXPECT_TRUE(observer->progress[0].complete);EXPECT_EQ(observer->progress[0].disconnected,2u);
    EXPECT_EQ(observer->progress[0].connected,0u);f.f.CheckUnpublished();
    const auto [bheader,bbytes]=ForkSibling(*first);
    ASSERT_TRUE(f.Submit(bbytes).connected);auto* b102=f.f.service->GetActiveTip();
    ASSERT_EQ(b102->hash,bheader.GetHash());ASSERT_NE(b102,a102);ASSERT_EQ(b102->pprev,f.parent);
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a102->hash,error))<<error;
    // Reconsider runs ABC under its real selected owner; expensive parent replay
    // is deferred until the actual root maintenance call below.
    EXPECT_EQ(f.f.service->GetActiveTip(),b102);
    for(const auto& block:f.f.blocks)ASSERT_TRUE(f.headers->AddHeader(block.header));
    ASSERT_TRUE(f.headers->AddHeader(first->Header()));ASSERT_TRUE(f.headers->AddHeader(second->Header()));
    consensus::BlockDownloadScheduler scheduler(f.headers.get(),f.files.get());
    scheduler.SetLocalTipHeight(102);
    scheduler.SetGetTipHeightCallback([&] {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        return f.f.service->GetActiveTip()->height;
    });
    scheduler.SetGetBlockHashAtHeightCallback([&](uint32_t height,uint256& hash) {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        return consensus::GetActiveChainHashAtHeight(f.f.service->GetActiveTip(),height,hash);
    });
    scheduler.SetSendGetDataCallback([](const uint256&,uint32_t){});
    std::map<uint256,unsigned> offers;
    scheduler.SetConnectBlockBytesCallback([&](const auto& bytes,const auto& hash,uint32_t height,const auto&) {
        ++offers[hash];
        const auto result=SubmitDownloadedOrchardBlock(f.f.service,f.owner,f.parallel,bytes,hash,height);
        if(result==OrchardNetworkDisposition::Connected)return consensus::ConnectBlockResult::CONNECTED;
        if(result==OrchardNetworkDisposition::Stored)return consensus::ConnectBlockResult::ACCEPTED_NOT_ACTIVE;
        return consensus::ConnectBlockResult::TEMPORARY_FAIL;
    });
    scheduler.OnHeadersProcessed();scheduler.Tick();
    ASSERT_TRUE(scheduler.OnOrchardBlockReceived(first->WireBytes()));
    ASSERT_TRUE(scheduler.OnOrchardBlockReceived(second->WireBytes()));
    const auto connected=f.queue->getMetrics().blocks_connected.load();
    const auto retained=f.queue->getMetrics().blocks_retained.load();
    const auto published=observer->event_count;
    scheduler.Tick();scheduler.Tick();
    ASSERT_EQ(f.f.service->GetActiveTip(),b102);
    EXPECT_EQ(scheduler.GetLocalTipHeight(),102u);
    EXPECT_FALSE(scheduler.IsBlockConnected(a102->hash));EXPECT_FALSE(scheduler.IsBlockConnected(a103->hash));
    EXPECT_TRUE(scheduler.HasReceivedBlock(a102->hash));EXPECT_TRUE(scheduler.HasReceivedBlock(a103->hash));
    EXPECT_EQ(offers[a102->hash],1u);EXPECT_EQ(offers[a103->hash],1u);
    EXPECT_EQ(f.queue->getMetrics().blocks_connected.load(),connected);
    EXPECT_EQ(f.queue->getMetrics().blocks_retained.load(),retained+2u);
    EXPECT_EQ(observer->event_count,published);
    // Further normal scheduler work must not re-offer bodies already retained.
    scheduler.Tick();EXPECT_EQ(offers[a102->hash],1u);EXPECT_EQ(offers[a103->hash],1u);
    // Only the real root maintenance transition supplies canonical completion.
    f.f.service->PumpReplayMetadataRecovery();ASSERT_EQ(f.f.service->GetActiveTip(),a103);
    ASSERT_EQ(observer->plan_count,2u);EXPECT_TRUE(observer->progress[1].complete);
    EXPECT_EQ(observer->progress[1].disconnected,1u);EXPECT_EQ(observer->progress[1].connected,2u);
    EXPECT_EQ(observer->event_count,published+3u);
    scheduler.Tick();
    // A synchronized scheduler clears its missing-block queue. Confirm the
    // actual selected chain, rather than querying the queue after it is gone.
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        uint256 selected102,selected103;
        ASSERT_TRUE(consensus::GetActiveChainHashAtHeight(f.f.service->GetActiveTip(),102,selected102));
        ASSERT_TRUE(consensus::GetActiveChainHashAtHeight(f.f.service->GetActiveTip(),103,selected103));
        EXPECT_EQ(selected102,a102->hash);EXPECT_EQ(selected103,a103->hash);
    }
    EXPECT_EQ(offers[a102->hash],1u);EXPECT_EQ(offers[a103->hash],1u);
    EXPECT_TRUE(scheduler.IsFullySynchronized());EXPECT_EQ(scheduler.GetLocalTipHeight(),103u);
    EXPECT_EQ(f.queue->getMetrics().blocks_connected.load(),connected);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
    const auto tip=f.f.db.getTip();ASSERT_TRUE(tip.ok());EXPECT_EQ(tip->hash,a103->hash);
}
// Mac v8.2.2: the active branch ended at an Orchard sibling while the
// replacement branch's bodies arrived. This reduced fixture exercises the
// same replacement planning with a short pre-Orchard history. It proves the
// cost of repeated detached preparation, not the cause of the live stall.
TEST(OrchardTypedFork, DescendantArrivalsBeforeRebindDoNotStarveForkActivation) {
    NetworkRoutingFixture f;
    f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    // Retain the transition parent's archival position. Older bodies are
    // available through the fixture database fallback, so this is not a
    // missing-history test.
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        const auto& parent=f.f.blocks.back();
        auto* index=dinero::FindBlockIndex(parent.GetHash());ASSERT_NE(index,nullptr);
        const auto position=f.files->writeBlock(parent.GetHash(),parent);ASSERT_TRUE(position.ok());
        CBlockIndex recorded=*index;recorded.file_number=position->file_number;
        recorded.data_pos=position->offset;recorded.data_size=position->size;
        rocksdb::WriteBatch batch;
        ASSERT_EQ(f.f.db.updateBlockIndex(f.f.token,&recorded,&batch),Status::Ok);
        ASSERT_EQ(f.f.db.writeBatch(f.f.token,std::move(batch),true),Status::Ok);
        index->file_number=recorded.file_number;index->data_pos=recorded.data_pos;
        index->data_size=recorded.data_size;
    }
    const auto first=f.Build();ASSERT_TRUE(first);
    ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* a102=f.f.service->GetActiveTip();ASSERT_EQ(a102->height,102u);
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    ASSERT_EQ(second->Height(),103u);
    ASSERT_TRUE(f.Submit(second->WireBytes()).connected);
    auto* a103=f.f.service->GetActiveTip();ASSERT_EQ(a103->pprev,a102);
    const auto third=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(third);
    ASSERT_EQ(third->Height(),104u);
    ASSERT_TRUE(f.Submit(third->WireBytes()).connected);
    auto* a104=f.f.service->GetActiveTip();ASSERT_EQ(a104->pprev,a103);
    std::vector<CBlockIndex*> arrivals{a104};
    std::vector<std::vector<uint8_t>> arrival_wires{third->WireBytes()};
    // Twenty-five replacement-branch bodies, the count observed on the Mac.
    // The first two are already available when activation starts; the other
    // twenty-three appear one at a time during detached parent replay.
    for(uint32_t height=105;height<=126;++height) {
        const auto next=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(next);
        ASSERT_EQ(next->Height(),height);
        arrival_wires.push_back(next->WireBytes());
        ASSERT_TRUE(f.Submit(arrival_wires.back()).connected);
        arrivals.push_back(f.f.service->GetActiveTip());
        ASSERT_EQ(arrivals.back()->height,height);
    }

    std::string error;
    ASSERT_TRUE(f.f.service->InvalidateBlock(a102->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),f.parent);
    const auto [bheader,bbytes]=ForkSibling(*first);
    ASSERT_TRUE(f.Submit(bbytes).connected);
    auto* b102=f.f.service->GetActiveTip();ASSERT_EQ(b102->hash,bheader.GetHash());
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a102->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),b102);

    // The real Mac's replacement branch had readable bodies but only
    // BLOCK_VALID_HEADER|BLOCK_HAVE_DATA (129), not prior transaction or undo
    // validation. The fixture built these bodies on an active branch to obtain
    // honest Orchard proofs, so reset their metadata to the observed incoming
    // state before exercising recovery. Later bodies remain header-only until
    // each one is staged by the replay hook.
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        std::vector<CBlockIndex*> branch{a102,a103};
        branch.insert(branch.end(),arrivals.begin(),arrivals.end());
        for(auto* index:branch) {
            auto metadata=f.f.db.getHeaderMetadata(index->hash);ASSERT_TRUE(metadata.ok());
            auto staged=*metadata;
            const bool arrival=index!=a102 && index!=a103;
            staged.status_flags=uint32_t(BLOCK_VALID_HEADER)|
                (arrival?0u:uint32_t(BLOCK_HAVE_DATA));
            if(arrival)staged.file_number=staged.data_pos=staged.data_size=0;
            staged.undo_file=staged.undo_pos=staged.undo_size=0;
            f.f.service->RemoveCandidate(index);
            ASSERT_EQ(f.f.db.putHeaderMetadata(f.f.token,index->hash,staged),Status::Ok);
            index->status=staged.status_flags;
            index->file_number=staged.file_number;
            index->data_pos=staged.data_pos;
            index->data_size=staged.data_size;
            index->undo_file=index->undo_pos=index->undo_size=0;
            ASSERT_EQ(index->status,arrival?1u:129u);
        }
        f.f.service->AddCandidate(a103);
    }

    consensus::HeaderChainSelector headers;
    for(const auto& block:f.f.blocks)ASSERT_TRUE(headers.AddHeader(block.header));
    ASSERT_TRUE(headers.AddHeader(first->Header()));
    ASSERT_TRUE(headers.AddHeader(second->Header()));
    consensus::BlockDownloadScheduler scheduler(&headers,f.files.get());
    scheduler.SetLocalTipHeight(102);
    scheduler.SetGetTipHeightCallback([&] {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        return f.f.service->GetActiveTip()->height;
    });
    scheduler.SetGetBlockHashAtHeightCallback([&](uint32_t height,uint256& hash) {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        return consensus::GetActiveChainHashAtHeight(f.f.service->GetActiveTip(),height,hash);
    });
    scheduler.SetSendGetDataCallback([](const uint256&,uint32_t){});
    scheduler.SetConnectBlockBytesCallback([&](const auto& bytes,const auto& hash,uint32_t height,const auto&) {
        const auto result=SubmitDownloadedOrchardBlock(f.f.service,f.owner,f.parallel,bytes,hash,height);
        if(result==OrchardNetworkDisposition::Connected)return consensus::ConnectBlockResult::CONNECTED;
        if(result==OrchardNetworkDisposition::Stored)return consensus::ConnectBlockResult::ACCEPTED_NOT_ACTIVE;
        return consensus::ConnectBlockResult::TEMPORARY_FAIL;
    });
    scheduler.OnHeadersProcessed();scheduler.Tick();
    ASSERT_TRUE(scheduler.OnOrchardBlockReceived(first->WireBytes()));
    ASSERT_TRUE(scheduler.OnOrchardBlockReceived(second->WireBytes()));
    ASSERT_EQ(scheduler.GetInFlightCount(),0u);
    ASSERT_EQ(f.f.service->GetActiveTip(),b102);
    size_t next_arrival=0;
    const auto stage_next_body=[&] {
        if(next_arrival==arrivals.size())return;
        const auto slot=next_arrival++;
        auto* index=arrivals[slot];
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        const auto& bytes=arrival_wires[slot];
        const std::string wire(bytes.begin(),bytes.end());
        const auto position=f.files->writeBlockBytes(index->hash,wire);
        OrchardAdmissionFixture::Require(position.ok());
        auto metadata=f.f.db.getHeaderMetadata(index->hash);
        OrchardAdmissionFixture::Require(metadata.ok());
        auto staged=*metadata;staged.status_flags=129;
        staged.file_number=position->file_number;staged.data_pos=position->offset;staged.data_size=position->size;
        OrchardAdmissionFixture::Require(f.f.db.putHeaderMetadata(f.f.token,index->hash,staged)==Status::Ok);
        index->status=staged.status_flags;index->file_number=staged.file_number;
        index->data_pos=staged.data_pos;index->data_size=staged.data_size;
        f.f.service->AddCandidate(index);
    };
    // Split the actual planner into capture, detached proof, and rebind.
    // A104 and A105 arrive after the A103 proof completed but before it can
    // bind. This is the deterministic state produced by arrivals during the
    // detached replay, with no callback in production code.
    OrchardActivationParentTestAccess prepared;
    ASSERT_TRUE(prepared.Capture(*f.f.service));
    ASSERT_TRUE(prepared.Complete(*f.f.service));
    stage_next_body();stage_next_body();
    ASSERT_EQ(next_arrival,2u);
    prepared.Apply(*f.f.service);
    ASSERT_EQ(f.f.service->GetActiveTip(),a103);

    // Stage the remaining descendants, as if they arrived while the daemon
    // can activate the completed continuation from the new selected prefix.
    while(next_arrival<arrivals.size())stage_next_body();
    ASSERT_EQ(next_arrival,arrivals.size());

    // An operator invalidation/reconsideration decision made after capture
    // must still stale the plan. The prefix rule never relaxes the exact
    // generation comparison used by the bind.
    OrchardActivationParentTestAccess stale;
    ASSERT_TRUE(stale.Capture(*f.f.service));
    ASSERT_TRUE(stale.Complete(*f.f.service));
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        rocksdb::WriteBatch batch;
        ASSERT_TRUE(f.f.service->StageNextBlockStatusGeneration(f.f.token,batch).has_value());
        ASSERT_EQ(f.f.db.writeBatch(f.f.token,std::move(batch),true),Status::Ok);
    }
    stale.Apply(*f.f.service);
    ASSERT_EQ(f.f.service->GetActiveTip(),a103);

    // Orchard connects one body per activation pass. The maintenance loop
    // must keep advancing after the proved prefix was bound, even though the
    // rest of the replacement branch was already present in the candidate
    // graph when the first pass ran.
    for(size_t pass=0;pass<2*arrivals.size() &&
            f.f.service->GetActiveTip()!=arrivals.back();++pass)
        f.f.service->ActivateBestChain();
    const auto tip=f.f.db.getTip();ASSERT_TRUE(tip.ok());EXPECT_EQ(tip->hash,arrivals.back()->hash);
}
// The active tip is the node's own one-block orphan; the network branch keeps
// growing while the detached preparation runs. Unlike the test above, descendants arrive through the real download
// and ingress path (as on a live node), not by writing index metadata.
TEST(OrchardTypedFork, OrphanTipSwitchesWhenDescendantsArriveThroughIngressDuringPreparation) {
    NetworkRoutingFixture f;
    f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        const auto& parent=f.f.blocks.back();
        auto* index=dinero::FindBlockIndex(parent.GetHash());ASSERT_NE(index,nullptr);
        const auto position=f.files->writeBlock(parent.GetHash(),parent);ASSERT_TRUE(position.ok());
        CBlockIndex recorded=*index;recorded.file_number=position->file_number;
        recorded.data_pos=position->offset;recorded.data_size=position->size;
        rocksdb::WriteBatch batch;
        ASSERT_EQ(f.f.db.updateBlockIndex(f.f.token,&recorded,&batch),Status::Ok);
        ASSERT_EQ(f.f.db.writeBatch(f.f.token,std::move(batch),true),Status::Ok);
        index->file_number=recorded.file_number;index->data_pos=recorded.data_pos;
        index->data_size=recorded.data_size;
    }
    // Network branch A102..A106, built active to obtain honest proofs.
    const auto first=f.Build();ASSERT_TRUE(first);
    ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* a102=f.f.service->GetActiveTip();ASSERT_EQ(a102->height,102u);
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    std::vector<std::shared_ptr<const OrchardMiningTemplate>> built;
    std::vector<CBlockIndex*> branch{a102};
    for(uint32_t height=103;height<=106;++height) {
        const auto next=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(next);
        ASSERT_EQ(next->Height(),height);
        ASSERT_TRUE(f.Submit(next->WireBytes()).connected);
        built.push_back(next);branch.push_back(f.f.service->GetActiveTip());
    }
    auto* a103=branch[1];

    // The node's own block B102 becomes its active tip (one-block orphan).
    std::string error;
    ASSERT_TRUE(f.f.service->InvalidateBlock(a102->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),f.parent);
    const auto [bheader,bbytes]=ForkSibling(*first);
    ASSERT_TRUE(f.Submit(bbytes).connected);
    auto* b102=f.f.service->GetActiveTip();ASSERT_EQ(b102->hash,bheader.GetHash());
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a102->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),b102);

    // Live state: A102/A103 bodies stored (VALID_HEADER|HAVE_DATA), A104..A106
    // known only by header until they arrive from the network.
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        for(auto* index:branch) {
            auto metadata=f.f.db.getHeaderMetadata(index->hash);ASSERT_TRUE(metadata.ok());
            auto staged=*metadata;
            const bool arrival=index!=a102 && index!=a103;
            staged.status_flags=uint32_t(BLOCK_VALID_HEADER)|(arrival?0u:uint32_t(BLOCK_HAVE_DATA));
            if(arrival)staged.file_number=staged.data_pos=staged.data_size=0;
            staged.undo_file=staged.undo_pos=staged.undo_size=0;
            f.f.service->RemoveCandidate(index);
            ASSERT_EQ(f.f.db.putHeaderMetadata(f.f.token,index->hash,staged),Status::Ok);
            index->status=staged.status_flags;
            index->file_number=staged.file_number;index->data_pos=staged.data_pos;
            index->data_size=staged.data_size;
            index->undo_file=index->undo_pos=index->undo_size=0;
        }
        f.f.service->AddCandidate(a103);
    }

    consensus::HeaderChainSelector headers;
    for(const auto& block:f.f.blocks)ASSERT_TRUE(headers.AddHeader(block.header));
    ASSERT_TRUE(headers.AddHeader(first->Header()));
    for(const auto& block:built)ASSERT_TRUE(headers.AddHeader(block->Header()));
    consensus::BlockDownloadScheduler scheduler(&headers,f.files.get());
    scheduler.SetLocalTipHeight(102);
    scheduler.SetGetTipHeightCallback([&] {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        return f.f.service->GetActiveTip()->height;
    });
    scheduler.SetGetBlockHashAtHeightCallback([&](uint32_t height,uint256& hash) {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        return consensus::GetActiveChainHashAtHeight(f.f.service->GetActiveTip(),height,hash);
    });
    scheduler.SetSendGetDataCallback([](const uint256&,uint32_t){});
    scheduler.SetConnectBlockBytesCallback([&](const auto& bytes,const auto& hash,uint32_t height,const auto&) {
        const auto result=SubmitDownloadedOrchardBlock(f.f.service,f.owner,f.parallel,bytes,hash,height);
        if(result==OrchardNetworkDisposition::Connected)return consensus::ConnectBlockResult::CONNECTED;
        if(result==OrchardNetworkDisposition::Stored)return consensus::ConnectBlockResult::ACCEPTED_NOT_ACTIVE;
        return consensus::ConnectBlockResult::TEMPORARY_FAIL;
    });
    scheduler.OnHeadersProcessed();scheduler.Tick();

    // Capture the switch to A103 and complete its detached proof.
    OrchardActivationParentTestAccess prepared;
    ASSERT_TRUE(prepared.Capture(*f.f.service));
    ASSERT_EQ(prepared.BestHash(),a103->hash);
    ASSERT_TRUE(prepared.Complete(*f.f.service));

    // While that preparation still owns the preparation slot (another thread
    // here, as in the daemon), A104 and A105 arrive through download/ingress.
    bool arrived_a104=false,arrived_a105=false;
    {
        std::mutex m;std::condition_variable cv;bool held=false,release=false;
        std::thread preparer([&] {
            auto slot=OrchardActivationParentTestAccess::HoldPreparation(*f.f.service);
            {std::lock_guard<std::mutex> l(m);held=true;}cv.notify_all();
            std::unique_lock<std::mutex> l(m);cv.wait(l,[&]{return release;});
        });
        {std::unique_lock<std::mutex> l(m);cv.wait(l,[&]{return held;});}
        // Unsolicited new-tip announcements reach block ingress directly.
        arrived_a104=f.Submit(built[1]->WireBytes()).retained();
        arrived_a105=f.Submit(built[2]->WireBytes()).retained();
        // A second peer relays the proved block itself again.
        (void)f.Submit(built[0]->WireBytes());
        {std::lock_guard<std::mutex> l(m);release=true;}cv.notify_all();
        preparer.join();
    }
    ASSERT_TRUE(arrived_a104 && arrived_a105);
    ASSERT_TRUE((branch[2]->status&BLOCK_HAVE_DATA) && (branch[3]->status&BLOCK_HAVE_DATA))
        <<"arrivals were not stored: "<<branch[2]->status<<" "<<branch[3]->status;
    ASSERT_EQ(f.f.service->GetActiveTip(),b102);
    {
        // The proved block's own record must be what the plan captured.
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        EXPECT_TRUE(prepared.BestRecordUnchanged(*a103))
            <<"A103 index record changed while descendants arrived";
    }
    prepared.Apply(*f.f.service);
    ASSERT_EQ(f.f.service->GetActiveTip(),a103)<<"completed proof was not bound after ingress arrivals";
}
TEST(OrchardTypedFork, InvalidatedProvedPrefixCannotBindArrivingDescendant) {
    NetworkRoutingFixture f;
    f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    // The detached replay reads the transition parent's archived body.
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        const auto& parent=f.f.blocks.back();
        auto* index=dinero::FindBlockIndex(parent.GetHash());ASSERT_NE(index,nullptr);
        const auto position=f.files->writeBlock(parent.GetHash(),parent);ASSERT_TRUE(position.ok());
        CBlockIndex recorded=*index;recorded.file_number=position->file_number;
        recorded.data_pos=position->offset;recorded.data_size=position->size;
        rocksdb::WriteBatch batch;
        ASSERT_EQ(f.f.db.updateBlockIndex(f.f.token,&recorded,&batch),Status::Ok);
        ASSERT_EQ(f.f.db.writeBatch(f.f.token,std::move(batch),true),Status::Ok);
        index->file_number=recorded.file_number;index->data_pos=recorded.data_pos;
        index->data_size=recorded.data_size;
    }
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* a102=f.f.service->GetActiveTip();
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    ASSERT_TRUE(f.Submit(second->WireBytes()).connected);auto* a103=f.f.service->GetActiveTip();
    const auto third=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(third);
    ASSERT_EQ(third->Height(),104u);
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a102->hash,error))<<error;
    const auto [bheader,bbytes]=ForkSibling(*first);
    ASSERT_TRUE(f.Submit(bbytes).connected);auto* b102=f.f.service->GetActiveTip();
    ASSERT_EQ(b102->hash,bheader.GetHash());
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a102->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),b102);
    OrchardActivationParentTestAccess proved;
    ASSERT_TRUE(proved.Capture(*f.f.service));
    ASSERT_TRUE(proved.Complete(*f.f.service));
    ASSERT_EQ(proved.BestHash(),a103->hash);
    ASSERT_TRUE(f.Submit(third->WireBytes()).retained());
    auto* a104=dinero::FindBlockIndex(third->Header().GetHash());ASSERT_NE(a104,nullptr);
    ASSERT_EQ(a104->pprev,a103);
    // The operator invalidates the proved prefix after its descendant made
    // the candidate newer. The rebind must not turn that stale proof into a
    // selected tip, even though the descendant has an available body.
    ASSERT_TRUE(f.f.service->InvalidateBlock(a103->hash,error))<<error;
    proved.Apply(*f.f.service);
    EXPECT_EQ(f.f.service->GetActiveTip(),b102);
    const auto durable=f.f.db.getTip();ASSERT_TRUE(durable.ok());EXPECT_EQ(durable->hash,b102->hash);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
TEST(OrchardTypedFork, CompetingHigherWorkBranchCannotBindObsoleteProof) {
    NetworkRoutingFixture f;
    f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        const auto& parent=f.f.blocks.back();
        auto* index=dinero::FindBlockIndex(parent.GetHash());ASSERT_NE(index,nullptr);
        const auto position=f.files->writeBlock(parent.GetHash(),parent);ASSERT_TRUE(position.ok());
        CBlockIndex recorded=*index;recorded.file_number=position->file_number;
        recorded.data_pos=position->offset;recorded.data_size=position->size;
        rocksdb::WriteBatch batch;
        ASSERT_EQ(f.f.db.updateBlockIndex(f.f.token,&recorded,&batch),Status::Ok);
        ASSERT_EQ(f.f.db.writeBatch(f.f.token,std::move(batch),true),Status::Ok);
        index->file_number=recorded.file_number;index->data_pos=recorded.data_pos;
        index->data_size=recorded.data_size;
    }
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* a102=f.f.service->GetActiveTip();
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    ASSERT_TRUE(f.Submit(second->WireBytes()).connected);auto* a103=f.f.service->GetActiveTip();
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a102->hash,error))<<error;
    const auto [bheader,bbytes]=ForkSibling(*first);
    ASSERT_TRUE(f.Submit(bbytes).connected);auto* b102=f.f.service->GetActiveTip();
    ASSERT_EQ(b102->hash,bheader.GetHash());
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a102->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),b102);
    OrchardActivationParentTestAccess proved;
    ASSERT_TRUE(proved.Capture(*f.f.service));
    ASSERT_TRUE(proved.Complete(*f.f.service));
    ASSERT_EQ(proved.BestHash(),a103->hash);
    // The selected sibling grows beyond the prepared replacement. The old
    // prefix is neither the best branch nor an ancestor of it, so its proof
    // must not displace the new higher-work chain at rebind.
    BlockAssembler competing(&f.f.db);WireOrchardAssembler(competing,f.f);
    const auto b103=competing.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(b103);
    // At equal work the selector chooses the lower hash. Give the sibling
    // that ordering deterministically so it connects before its H104 child
    // makes the competing branch strictly heavier.
    auto b103_header=b103->Header();
    for(uint32_t attempt=0;attempt<100000 && !(b103_header.GetHash()<a103->hash);++attempt)
        ++b103_header.nonce;
    ASSERT_LT(b103_header.GetHash(),a103->hash);
    auto b103_wire=b103->WireBytes();const auto b103_prefix=b103_header.SerializeForHash();
    std::copy(b103_prefix.begin(),b103_prefix.end(),b103_wire.begin());
    ASSERT_TRUE(f.Submit(b103_wire).connected);
    const auto b104=competing.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(b104);
    ASSERT_TRUE(f.Submit(b104->WireBytes()).connected);
    auto* selected=f.f.service->GetActiveTip();ASSERT_EQ(selected->height,104u);
    ASSERT_EQ(selected->pprev->pprev,b102);
    proved.Apply(*f.f.service);
    EXPECT_EQ(f.f.service->GetActiveTip(),selected);
    const auto durable=f.f.db.getTip();ASSERT_TRUE(durable.ok());EXPECT_EQ(durable->hash,selected->hash);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
namespace {
void BranchReplayHistory(CanonicalPoolFixture& f) {
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        std::lock_guard<std::recursive_mutex> graph(g_block_index_mutex);
        for(uint32_t height=0;height<f.f.blocks.size();++height) {
            const auto& body=f.f.blocks[height];const auto hash=body.GetHash();
            auto* index=dinero::FindBlockIndex(hash);ASSERT_NE(index,nullptr);
            const auto position=f.files->writeBlock(hash,body);ASSERT_TRUE(position.ok());
            CBlockIndex recorded=*index;recorded.file_number=position->file_number;
            recorded.data_pos=position->offset;recorded.data_size=position->size;
            rocksdb::WriteBatch batch;
            ASSERT_EQ(f.f.db.updateBlockIndex(f.f.token,&recorded,&batch),Status::Ok);
            ASSERT_EQ(f.f.db.writeBatch(f.f.token,std::move(batch),true),Status::Ok);
            index->file_number=recorded.file_number;index->data_pos=recorded.data_pos;
            index->data_size=recorded.data_size;
            const auto stored=ReadRuntimeBlockUnderLock(f.f.db,f.files.get(),hash,height);
            ASSERT_TRUE(stored.ok());ASSERT_FALSE(stored->IsOrchardProfile());
            EXPECT_EQ(stored->Historical().Serialize(),body.Serialize());
        }
    }

}
auto BranchReplayWrongProof(const OrchardMiningTemplate& built) {
    const auto block=OrchardBlockCandidate::DecodeExact(built.WireBytes());
    OrchardAdmissionFixture::Require(bool(block.Utreexo()) && !block.Utreexo()->spent_outputs.empty());
    auto proof=*block.Utreexo();++proof.spent_outputs.front().value;
    auto wire=block.WireBytes();wire.resize(wire.size()-block.Utreexo()->serialize().size());
    const auto suffix=proof.serialize();wire.insert(wire.end(),suffix.begin(),suffix.end());
    const auto decoded=OrchardBlockCandidate::DecodeExact(wire);
    OrchardAdmissionFixture::Require(decoded.Header().GetHash()==block.Header().GetHash() &&
        decoded.MatchesTransactionRoot() && decoded.WireBytes()!=block.WireBytes());
    return wire;
}
}
TEST(OrchardBranchReplay, InvalidLateProofRefusesBeforeAnyReorgEffect) {
    CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* a102=f.f.service->GetActiveTip();const auto parent_tx=first->Transactions()[1];
    const MempoolTransaction spend(SelectionSpend(f.f,OutPoint(parent_tx.GetTxid(),0),parent_tx.OutputCoin(0,102),100000));
    ASSERT_TRUE(f.f.ingress->SubmitBody(spend,TxOrigin::INTERNAL).accepted());
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    const auto bad=BranchReplayWrongProof(*second);
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a102->hash,error))<<error;
    const auto [header,bytes]=ForkSibling(*first);ASSERT_TRUE(f.Submit(bytes).connected);
    auto* selected=f.f.service->GetActiveTip();ASSERT_EQ(selected->hash,header.GetHash());
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a102->hash,error))<<error;
    ASSERT_TRUE(f.Submit(bad).retained());ASSERT_EQ(f.f.service->GetActiveTip(),selected);
    const auto events=observer->event_count,plans=observer->plan_count;
    const auto state=f.f.db.getOrchardState();ASSERT_TRUE(state.ok());
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    EXPECT_FALSE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan));
    f.f.service->PumpReplayMetadataRecovery();
    EXPECT_EQ(f.f.service->GetActiveTip(),selected);EXPECT_EQ(observer->event_count,events);
    EXPECT_EQ(observer->plan_count,plans);EXPECT_EQ(*f.f.db.getOrchardState(),*state);
    EXPECT_EQ(f.f.db.getTip()->hash,selected->hash);EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
    const auto meta=f.f.db.getHeaderMetadata(second->Header().GetHash());ASSERT_TRUE(meta.ok());
    EXPECT_EQ(meta->status_flags&(BLOCK_FAILED_VALID|BLOCK_FAILED_CHILD|BLOCK_HAVE_UNDO),0u);
}
TEST(OrchardBranchReplay, PostActivationForkReplaysTheCompletePrefix) {
    CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* common=f.f.service->GetActiveTip();const auto parent_tx=first->Transactions()[1];
    const MempoolTransaction spend(SelectionSpend(f.f,OutPoint(parent_tx.GetTxid(),0),parent_tx.OutputCoin(0,102),100000));
    ASSERT_TRUE(f.f.ingress->SubmitBody(spend,TxOrigin::INTERNAL).accepted());
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    ASSERT_TRUE(f.Submit(second->WireBytes()).connected);auto* a103=f.f.service->GetActiveTip();
    const auto third=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(third);
    ASSERT_TRUE(f.Submit(third->WireBytes()).connected);auto* a104=f.f.service->GetActiveTip();
    ASSERT_EQ(a104->height,104u);const auto state=f.f.db.getOrchardState();ASSERT_TRUE(state.ok());
    const auto sets=f.f.db.getOrchardCommitmentSets(*state);ASSERT_TRUE(sets.ok());
    EXPECT_EQ(sets->anchor_references,3u);
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a103->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),common);
    const auto [header,bytes]=ForkSibling(*second);ASSERT_TRUE(f.Submit(bytes).connected);
    auto* b103=f.f.service->GetActiveTip();ASSERT_EQ(b103->hash,header.GetHash());
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a103->hash,error))<<error;
    ASSERT_TRUE(f.Submit(third->WireBytes()).retained());ASSERT_EQ(f.f.service->GetActiveTip(),b103);
    const auto events=observer->event_count,plans=observer->plan_count;
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan));
    EXPECT_EQ(f.f.service->GetActiveTip(),b103);EXPECT_EQ(observer->plan_count,plans);
    ShieldedStateStartupTestAccess::ApplyActivationPlan(*f.f.service,plan);
    ASSERT_EQ(f.f.service->GetActiveTip(),a104);EXPECT_EQ(observer->event_count,events+3);
    ASSERT_EQ(observer->plan_count,plans+1);EXPECT_TRUE(observer->progress[plans].complete);
    EXPECT_EQ(observer->progress[plans].disconnected,1u);EXPECT_EQ(observer->progress[plans].connected,2u);
    EXPECT_EQ(*f.f.db.getOrchardState(),*state);
    EXPECT_EQ(*f.f.db.getOrchardCommitmentSets(*state),*sets);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
namespace {
// Mainnet commits the catalog from Orchard activation; the fork path relies
// on it. Set before the fixture builds and proves its parent.
struct CatalogCommitmentFromActivation {
    ChainParams saved=Params();
    CatalogCommitmentFromActivation(){MutableParams().orchard_catalog_commitment_activation_height=102;}
    ~CatalogCommitmentFromActivation(){MutableParams()=saved;}
};
// Active tip B107 is a one-block orphan (sibling of A107); the network branch
// A107,A108 has more work. Fork F=A106. Activation parent is height 101.
struct OneBlockOrphanSwitch {
    CBlockIndex* b107=nullptr;CBlockIndex* a108=nullptr;
    // Blocks of the network branch above A108, when it is longer.
    std::vector<uint256> later;
    void Build(CanonicalPoolFixture& f,uint32_t top=108) {
        ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
        const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
        BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
        std::vector<std::shared_ptr<const OrchardMiningTemplate>> built;
        for(uint32_t height=103;height<=top;++height) {
            const auto next=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(next);
            ASSERT_EQ(next->Height(),height);ASSERT_TRUE(f.Submit(next->WireBytes()).connected);
            built.push_back(next);
            if(height==108)a108=f.f.service->GetActiveTip();
            else if(height>108)later.push_back(f.f.service->GetActiveTip()->hash);
        }
        ASSERT_NE(a108,nullptr);ASSERT_EQ(a108->height,108u);
        auto* a107=a108->pprev;auto* a106=a107->pprev;
        std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a107->hash,error))<<error;
        ASSERT_EQ(f.f.service->GetActiveTip(),a106);
        const auto [header,bytes]=ForkSibling(*built[4]);ASSERT_TRUE(f.Submit(bytes).connected);
        b107=f.f.service->GetActiveTip();ASSERT_EQ(b107->hash,header.GetHash());
        ASSERT_TRUE(f.f.service->ReconsiderBlock(a107->hash,error))<<error;
        ASSERT_TRUE(f.Submit(built.back()->WireBytes()).retained());
        ASSERT_EQ(f.f.service->GetActiveTip(),b107);
    }
};
struct BranchCapOverride {
    explicit BranchCapOverride(uint32_t cap){OrchardBranchReplay::test_maximum_branch_blocks=cap;}
    ~BranchCapOverride(){OrchardBranchReplay::test_maximum_branch_blocks=0;}
};
}
// A shallow switch must not depend on how far the chain has grown above the
// activation parent: with a small test cap on the replayed branch length, a
// one-block orphan must still switch.
TEST(OrchardBranchReplay, OneBlockOrphanSwitchBeyondReplayCapSucceeds) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f));
    BranchCapOverride cap(4);
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    (void)ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan);
    ShieldedStateStartupTestAccess::ApplyActivationPlan(*f.f.service,plan);
    EXPECT_EQ(f.f.service->GetActiveTip(),s.a108)<<"one-block orphan switch refused by the height cap";
}
// Work for a switch must depend on the fork depth, not on the chain's age:
// a one-deep orphan replaced by two network blocks validates two bodies.
TEST(OrchardBranchReplay, OneBlockOrphanSwitchAppendsOnlyForkDepthBodies) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f));
    OrchardBranchReplay::appended_bodies_for_test=0;
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan));
    ShieldedStateStartupTestAccess::ApplyActivationPlan(*f.f.service,plan);
    ASSERT_EQ(f.f.service->GetActiveTip(),s.a108);
    EXPECT_EQ(OrchardBranchReplay::appended_bodies_for_test.load(),2u);
}
struct OrchardForkBranchCorruptionTestAccess {
    // Overwrites the retained Orchard undo row of one block with bytes that
    // do not decode. Test-only damage of the node's own store.
    static void CorruptUndo(ChainDB& db,const uint256& block) {
        std::string key="O1U";key.append(reinterpret_cast<const char*>(block.data),32);
        ASSERT_TRUE(db.db_->Put(rocksdb::WriteOptions(),db.shieldedStateHandle(),key,"damaged").ok());
    }
    // Overwrites the stored header row of one deep block. The full-node fork
    // path reads stored headers back to genesis; the tip audit does not.
    static void CorruptHeader(ChainDB& db,const uint256& block) {
        ASSERT_TRUE(db.db_->Put(rocksdb::WriteOptions(),db.cf_[db.idx_headers_].get(),db.makeHeaderKey(block),"damaged").ok());
    }
    // Takes the stored header row of one block away and returns it.
    static void TakeHeader(ChainDB& db,const uint256& block,std::string& row) {
        auto* const headers=db.cf_[db.idx_headers_].get();const auto key=db.makeHeaderKey(block);
        ASSERT_TRUE(db.db_->Get(rocksdb::ReadOptions(),headers,key,&row).ok());
        ASSERT_TRUE(db.db_->Delete(rocksdb::WriteOptions(),headers,key).ok());
    }
    static void PutHeader(ChainDB& db,const uint256& block,const std::string& row) {
        ASSERT_TRUE(db.db_->Put(rocksdb::WriteOptions(),db.cf_[db.idx_headers_].get(),db.makeHeaderKey(block),row).ok());
    }
    static void PutCatalogState(ChainDB& db,const uint256& block,const std::string& bytes) {
        std::string key(1,ChainDB::PREFIX_UTREEXO_META);key+="orchard_catalog_v1/state/";
        key.append(reinterpret_cast<const char*>(block.data),32);
        ASSERT_TRUE(db.db_->Put(rocksdb::WriteOptions(),db.cf_[db.idx_utreexo_].get(),key,bytes).ok());
    }
    // Rewrites the stored catalog record of one block with a different (but
    // well-formed, correctly checksummed) transaction membership root. F's own
    // commitments do not bind it; the incoming replay refuses it. Returns the
    // original bytes so the caller can restore them.
    static void CorruptCatalogMembership(ChainDB& db,const uint256& block,std::string& original) {
        const auto bytes=db.getOrchardCatalogState(block);ASSERT_TRUE(bytes.ok());original=*bytes;
        auto state=storage::catalog::State::Decode(*bytes);
        ASSERT_FALSE(state.transactions.IsNull())<<"fixture: F has catalog transactions";
        state.transactions.data[0]^=1;
        ASSERT_NO_FATAL_FAILURE(PutCatalogState(db,block,state.Encode()));
        ASSERT_TRUE(db.getOrchardCatalogState(block).ok())<<"damaged record must still decode";
    }
};
namespace {
struct ForkDepthOverride {
    explicit ForkDepthOverride(int64_t depth){g_test_max_fork_reorg_depth=depth;}
    ~ForkDepthOverride(){g_test_max_fork_reorg_depth=-1;}
};
}
// The fork-seeded preparation starts from the live state through the captured
// outgoing path. If the active branch moved after capture, completion must
// refuse rather than prove against a state that is no longer live.
TEST(OrchardBranchReplay, ForkBranchRefusesWhenActiveTipMovesBeforeCompletion) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f));
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    // The selected chain moves after the plan was captured (operator
    // invalidates the node's own tip; the active tip falls back to the fork).
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(s.b107->hash,error))<<error;
    auto* tip=f.f.service->GetActiveTip();ASSERT_NE(tip,s.b107);
    const auto state=*f.f.db.getOrchardState();const auto events=observer->event_count;
    EXPECT_FALSE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan));
    ShieldedStateStartupTestAccess::ApplyActivationPlan(*f.f.service,plan);
    EXPECT_EQ(f.f.service->GetActiveTip(),tip);EXPECT_EQ(observer->event_count,events);
    EXPECT_EQ(*f.f.db.getOrchardState(),state);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
// Guard: the selected chain moves after completion but before bind. The exact
// plan snapshot refuses first; the fork-base live-state bind check backs it.
TEST(OrchardBranchReplay, ForkBranchCompletedPlanNotAppliedAfterTipMoves) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f));
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan));
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(s.b107->hash,error))<<error;
    auto* tip=f.f.service->GetActiveTip();ASSERT_NE(tip,s.b107);
    const auto state=*f.f.db.getOrchardState();const auto events=observer->event_count;
    ShieldedStateStartupTestAccess::ApplyActivationPlan(*f.f.service,plan);
    EXPECT_EQ(f.f.service->GetActiveTip(),tip);EXPECT_EQ(observer->event_count,events);
    EXPECT_EQ(*f.f.db.getOrchardState(),state);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
// Damaged stored undo above the fork: preparation refuses before any effect.
TEST(OrchardBranchReplay, ForkBranchCorruptUndoRefusesBeforeAnyEffect) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f));
    const auto state=*f.f.db.getOrchardState();
    const auto events=observer->event_count,plans=observer->plan_count;
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    ASSERT_NO_FATAL_FAILURE(OrchardForkBranchCorruptionTestAccess::CorruptUndo(f.f.db,s.b107->hash));
    EXPECT_FALSE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan));
    ShieldedStateStartupTestAccess::ApplyActivationPlan(*f.f.service,plan);
    EXPECT_EQ(f.f.service->GetActiveTip(),s.b107);
    EXPECT_EQ(observer->event_count,events);EXPECT_EQ(observer->plan_count,plans);
    EXPECT_EQ(*f.f.db.getOrchardState(),state);
}
// Full nodes store per-block catalog states only once the catalog commitment
// is active. A profile whose catalog commitment activates after Orchard (or
// never) has no catalog at F: the fork path must not be chosen there, or every
// such switch would refuse forever with no fallback.
TEST(OrchardBranchReplay, ForkBranchNotChosenWithoutCatalogCommitmentAtFork) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f));
    OrchardActivationParentTestAccess control;ASSERT_TRUE(control.Capture(*f.f.service));
    ASSERT_TRUE(control.UsesForkBase())<<"fixture: catalog active at F must use the fork path";
    const auto params=Params();
    struct Restore {ChainParams params;~Restore(){MutableParams()=params;}} restore{params};
    // F=106: no catalog at F (107, never), or none at F-1 (106).
    for(const uint32_t catalog:{UINT32_MAX,s.b107->height,s.b107->height-1}) {
        MutableParams().orchard_catalog_commitment_activation_height=catalog;
        OrchardActivationParentTestAccess plan;(void)plan.Capture(*f.f.service);
        EXPECT_FALSE(plan.UsesForkBase())<<"catalog activation "<<catalog;
    }
}
// A fork plan refused because of the node's own data is not rebuilt for the
// same switch: the next pass takes the activation-parent path instead of
// retrying the same refusal forever.
TEST(OrchardBranchReplay, ForkBranchLocalRefusalFallsBackToActivationParentPath) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f));
    OrchardActivationParentTestAccess first;ASSERT_TRUE(first.Capture(*f.f.service));ASSERT_TRUE(first.UsesForkBase());
    const auto deep=f.f.db.getBlockHashByHeight(50);ASSERT_TRUE(deep.ok());
    ASSERT_NO_FATAL_FAILURE(OrchardForkBranchCorruptionTestAccess::CorruptHeader(f.f.db,*deep));
    EXPECT_FALSE(first.Complete(*f.f.service));
    OrchardActivationParentTestAccess second;ASSERT_TRUE(second.Capture(*f.f.service))<<"no plan captured at all";
    EXPECT_FALSE(second.UsesForkBase())<<"refused fork plan was rebuilt for the same switch";
}
// A node was off after its last block lost, and the better branch is long. The
// switch takes only the blocks that beat the tip. Their successors, which are
// stored but have no record yet, cannot hold it up; they follow one by one.
TEST(OrchardBranchReplay, ALongBetterBranchIsEnteredWithItsFirstBlocks) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f,113));ASSERT_EQ(s.later.size(),5u);
    std::vector<std::string> rows(s.later.size());
    for(size_t i=0;i<rows.size();++i)
        ASSERT_NO_FATAL_FAILURE(OrchardForkBranchCorruptionTestAccess::TakeHeader(f.f.db,s.later[i],rows[i]));
    OrchardBranchReplay::appended_bodies_for_test=0;
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan))<<"the whole branch was asked for";
    ShieldedStateStartupTestAccess::ApplyActivationPlan(*f.f.service,plan);
    ASSERT_EQ(f.f.service->GetActiveTip(),s.a108);
    EXPECT_EQ(OrchardBranchReplay::appended_bodies_for_test.load(),2u);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
    for(size_t i=0;i<rows.size();++i)
        ASSERT_NO_FATAL_FAILURE(OrchardForkBranchCorruptionTestAccess::PutHeader(f.f.db,s.later[i],rows[i]));
    for(size_t i=0;i<rows.size();++i)f.f.service->ActivateBestChain();
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,s.later.back())<<"stopped at "<<f.f.service->GetActiveTip()->height;
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
// The rest of such a branch is on disk already. Nothing else asks for these
// blocks again, so one maintenance step has to bring in all of them.
TEST(OrchardBranchReplay, OneMaintenanceStepFollowsTheWholeBetterBranch) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f,113));ASSERT_EQ(s.later.size(),5u);
    f.f.service->PumpReplayMetadataRecovery();
    EXPECT_EQ(f.f.service->GetActiveTip()->hash,s.later.back())<<"stopped at "<<f.f.service->GetActiveTip()->height;
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
// A record that is only still to come is not damage of the node's own data.
TEST(OrchardBranchReplay, ForkBranchWaitsForARecordThatIsStillToCome) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f));
    std::string row;ASSERT_NO_FATAL_FAILURE(OrchardForkBranchCorruptionTestAccess::TakeHeader(f.f.db,s.a108->hash,row));
    OrchardActivationParentTestAccess first;ASSERT_TRUE(first.Capture(*f.f.service));ASSERT_TRUE(first.UsesForkBase());
    EXPECT_FALSE(first.Complete(*f.f.service));
    ASSERT_NO_FATAL_FAILURE(OrchardForkBranchCorruptionTestAccess::PutHeader(f.f.db,s.a108->hash,row));
    OrchardActivationParentTestAccess second;ASSERT_TRUE(second.Capture(*f.f.service))<<"no plan captured at all";
    EXPECT_TRUE(second.UsesForkBase())<<"a missing record sent this switch to the activation-parent path";
}
// A refusal because the chain moved is not damage of the node's own data: it
// must not pin the switch to the activation-parent path if the chain returns.
TEST(OrchardBranchReplay, ForkBranchTipMoveIsNotRecordedAsLocalRefusal) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f));
    OrchardActivationParentTestAccess first;ASSERT_TRUE(first.Capture(*f.f.service));ASSERT_TRUE(first.UsesForkBase());
    const auto fork=s.b107->pprev->hash,best=first.BestHash(),active=s.b107->hash;
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(s.b107->hash,error))<<error;
    EXPECT_FALSE(first.Complete(*f.f.service));
    EXPECT_FALSE(OrchardActivationParentTestAccess::ForkPathRefused(*f.f.service,fork,best,active))
        <<"a moved chain was recorded as a local-data refusal";
}
// A refusal inside the incoming replay cannot tell a damaged stored seed (a
// catalog record at F that is well-formed but wrong) from an invalid incoming
// block: both surface as a refusal while appending. Neither path marks the
// block invalid, so falling back would make every retry of an invalid branch
// pay the activation-parent replay. The cheap fork path is retried instead.
TEST(OrchardBranchReplay, ForkBranchReplayRefusalKeepsForkPath) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f));
    OrchardActivationParentTestAccess first;ASSERT_TRUE(first.Capture(*f.f.service));ASSERT_TRUE(first.UsesForkBase());
    const auto fork=s.b107->pprev->hash;std::string original;
    ASSERT_NO_FATAL_FAILURE(OrchardForkBranchCorruptionTestAccess::CorruptCatalogMembership(f.f.db,fork,original));
    EXPECT_FALSE(first.Complete(*f.f.service));
    // The record is also the live tip's parent catalog; restore it so the next
    // pass's tip audit passes and only a recorded refusal could decide the path.
    ASSERT_NO_FATAL_FAILURE(OrchardForkBranchCorruptionTestAccess::PutCatalogState(f.f.db,fork,original));
    OrchardActivationParentTestAccess second;ASSERT_TRUE(second.Capture(*f.f.service))<<"no plan captured at all";
    EXPECT_TRUE(second.UsesForkBase())<<"a replay refusal sent this switch to the activation-parent path";
}
// Guard: a disconnect deeper than the fork-path limit keeps today's
// activation-parent path (still subject to its own height cap).
TEST(OrchardBranchReplay, ForkBranchDeeperThanLimitUsesActivationParentPath) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;f.f.service->setRuntimeBlockNotifications(std::make_shared<TypedForkNotices>());
    OneBlockOrphanSwitch s;ASSERT_NO_FATAL_FAILURE(s.Build(f));
    ForkDepthOverride depth(0);
    OrchardBranchReplay::appended_bodies_for_test=0;
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan));
    ShieldedStateStartupTestAccess::ApplyActivationPlan(*f.f.service,plan);
    EXPECT_EQ(f.f.service->GetActiveTip(),s.a108);
    EXPECT_GT(OrchardBranchReplay::appended_bodies_for_test.load(),2u);
}
// Same end-to-end switch on the mainnet configuration (catalog committed from
// activation): proved from fork block A102, the activation block itself.
TEST(OrchardBranchReplay, PostActivationForkFromActivationBlockAppliesEndToEnd) {
    CatalogCommitmentFromActivation catalog;CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* common=f.f.service->GetActiveTip();const auto parent_tx=first->Transactions()[1];
    const MempoolTransaction spend(SelectionSpend(f.f,OutPoint(parent_tx.GetTxid(),0),parent_tx.OutputCoin(0,102),100000));
    ASSERT_TRUE(f.f.ingress->SubmitBody(spend,TxOrigin::INTERNAL).accepted());
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    ASSERT_TRUE(f.Submit(second->WireBytes()).connected);auto* a103=f.f.service->GetActiveTip();
    const auto third=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(third);
    ASSERT_TRUE(f.Submit(third->WireBytes()).connected);auto* a104=f.f.service->GetActiveTip();
    ASSERT_EQ(a104->height,104u);const auto state=f.f.db.getOrchardState();ASSERT_TRUE(state.ok());
    const auto sets=f.f.db.getOrchardCommitmentSets(*state);ASSERT_TRUE(sets.ok());
    EXPECT_EQ(sets->anchor_references,3u);
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a103->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),common);
    const auto [header,bytes]=ForkSibling(*second);ASSERT_TRUE(f.Submit(bytes).connected);
    auto* b103=f.f.service->GetActiveTip();ASSERT_EQ(b103->hash,header.GetHash());
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a103->hash,error))<<error;
    ASSERT_TRUE(f.Submit(third->WireBytes()).retained());ASSERT_EQ(f.f.service->GetActiveTip(),b103);
    const auto events=observer->event_count,plans=observer->plan_count;
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan));
    EXPECT_EQ(f.f.service->GetActiveTip(),b103);EXPECT_EQ(observer->plan_count,plans);
    ASSERT_TRUE(OrchardActivationParentTestAccess::UsesForkBase(*plan))<<"must take the fork path";
    ShieldedStateStartupTestAccess::ApplyActivationPlan(*f.f.service,plan);
    ASSERT_EQ(f.f.service->GetActiveTip(),a104);EXPECT_EQ(observer->event_count,events+3);
    ASSERT_EQ(observer->plan_count,plans+1);EXPECT_TRUE(observer->progress[plans].complete);
    EXPECT_EQ(observer->progress[plans].disconnected,1u);EXPECT_EQ(observer->progress[plans].connected,2u);
    EXPECT_EQ(*f.f.db.getOrchardState(),*state);
    EXPECT_EQ(*f.f.db.getOrchardCommitmentSets(*state),*sets);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
TEST(OrchardBranchReplay, RepeatedPostActivationForkReusesCompletedParentProof) {
    // Exercises the activation-parent proof cache, which full-profile switches
    // within the fork-depth limit no longer use (compact and deep switches do).
    ForkDepthOverride activation_parent_path(0);
    CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* common=f.f.service->GetActiveTip();const auto parent_tx=first->Transactions()[1];
    const MempoolTransaction spend(SelectionSpend(f.f,OutPoint(parent_tx.GetTxid(),0),parent_tx.OutputCoin(0,102),100000));
    ASSERT_TRUE(f.f.ingress->SubmitBody(spend,TxOrigin::INTERNAL).accepted());
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    ASSERT_TRUE(f.Submit(second->WireBytes()).connected);auto* a103=f.f.service->GetActiveTip();
    const auto third=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(third);
    ASSERT_TRUE(f.Submit(third->WireBytes()).connected);auto* a104=f.f.service->GetActiveTip();
    const auto state=f.f.db.getOrchardState();ASSERT_TRUE(state.ok());
    const auto sets=f.f.db.getOrchardCommitmentSets(*state);ASSERT_TRUE(sets.ok());
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a103->hash,error))<<error;
    ASSERT_EQ(f.f.service->GetActiveTip(),common);
    const auto [header,bytes]=ForkSibling(*second);ASSERT_TRUE(f.Submit(bytes).connected);
    auto* b103=f.f.service->GetActiveTip();ASSERT_EQ(b103->hash,header.GetHash());
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a103->hash,error))<<error;
    ASSERT_TRUE(f.Submit(third->WireBytes()).retained());ASSERT_EQ(f.f.service->GetActiveTip(),b103);
    // Each preparation of this fork needs the activation parent proof more
    // than once (outgoing and incoming owners). Across both preparations the
    // parent is replayed from genesis at most once; every later need adopts it.
    // Start cold, as after a restart: the first preparation replays once,
    // and its other need for the same parent adopts that result.
    using Access=OrchardActivationParentTestAccess;Access::ResetParentCache(*f.f.service);
    const auto replays=Access::ParentReplays(*f.f.service),hits=Access::ParentCacheHits(*f.f.service);
    auto discarded=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,discarded));
    const auto first_replays=Access::ParentReplays(*f.f.service)-replays;
    const auto first_hits=Access::ParentCacheHits(*f.f.service)-hits;
    EXPECT_EQ(first_replays,1u);EXPECT_GT(first_hits,0u);
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan));
    EXPECT_EQ(Access::ParentReplays(*f.f.service)-replays,first_replays);
    EXPECT_GT(Access::ParentCacheHits(*f.f.service)-hits,first_hits);
    std::cout<<"[catalog-reuse] cold first preparation replays="<<first_replays<<" hits="<<first_hits
        <<"; second preparation replays=0 hits="<<(Access::ParentCacheHits(*f.f.service)-hits-first_hits)<<"\n";
    EXPECT_EQ(f.f.service->GetActiveTip(),b103);
    // The reused proof commits exactly the same reorg result.
    const auto plans=observer->plan_count;
    ShieldedStateStartupTestAccess::ApplyActivationPlan(*f.f.service,plan);
    ASSERT_EQ(f.f.service->GetActiveTip(),a104);
    ASSERT_EQ(observer->plan_count,plans+1);EXPECT_TRUE(observer->progress[plans].complete);
    EXPECT_EQ(*f.f.db.getOrchardState(),*state);
    EXPECT_EQ(*f.f.db.getOrchardCommitmentSets(*state),*sets);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
TEST(OrchardBranchReplay, FailedPreparationFromReusedParentEvictsTheEntry) {
    CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* a102=f.f.service->GetActiveTip();const auto parent_tx=first->Transactions()[1];
    const MempoolTransaction spend(SelectionSpend(f.f,OutPoint(parent_tx.GetTxid(),0),parent_tx.OutputCoin(0,102),100000));
    ASSERT_TRUE(f.f.ingress->SubmitBody(spend,TxOrigin::INTERNAL).accepted());
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    const auto bad=BranchReplayWrongProof(*second);
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(a102->hash,error))<<error;
    const auto [header,bytes]=ForkSibling(*first);ASSERT_TRUE(f.Submit(bytes).connected);
    auto* selected=f.f.service->GetActiveTip();ASSERT_EQ(selected->hash,header.GetHash());
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a102->hash,error))<<error;
    ASSERT_TRUE(f.Submit(bad).retained());ASSERT_EQ(f.f.service->GetActiveTip(),selected);
    using Access=OrchardActivationParentTestAccess;Access::ResetParentCache(*f.f.service);
    // A cold attempt replays the parent once and retains it (its first, valid
    // need); its later need adopts that proof, meets the invalid branch and
    // fails, which drops the entry instead of keeping it for every retry.
    auto replays=Access::ParentReplays(*f.f.service);auto hits=Access::ParentCacheHits(*f.f.service);
    auto cold=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    EXPECT_FALSE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,cold));
    EXPECT_EQ(Access::ParentReplays(*f.f.service),replays+1);
    EXPECT_GT(Access::ParentCacheHits(*f.f.service),hits);
    EXPECT_FALSE(Access::HasParentCache(*f.f.service));
    // So the next attempt replays from genesis again, as before reuse existed.
    replays=Access::ParentReplays(*f.f.service);
    auto retry=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    EXPECT_FALSE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,retry));
    EXPECT_EQ(Access::ParentReplays(*f.f.service),replays+1);
    EXPECT_FALSE(Access::HasParentCache(*f.f.service));
    EXPECT_EQ(f.f.service->GetActiveTip(),selected);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}
TEST(OrchardBranchReplay, ChangedProofWireAfterPreparationRefusesBeforeRollback) {
    CanonicalPoolFixture f;auto observer=std::make_shared<TypedForkNotices>();
    f.f.service->setRuntimeBlockNotifications(observer);ASSERT_NO_FATAL_FAILURE(BranchReplayHistory(f));
    const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).connected);
    auto* a102=f.f.service->GetActiveTip();const auto parent_tx=first->Transactions()[1];
    const MempoolTransaction spend(SelectionSpend(f.f,OutPoint(parent_tx.GetTxid(),0),parent_tx.OutputCoin(0,102),100000));
    ASSERT_TRUE(f.f.ingress->SubmitBody(spend,TxOrigin::INTERNAL).accepted());
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);
    const auto bad=BranchReplayWrongProof(*second);std::string error;
    ASSERT_TRUE(f.f.service->InvalidateBlock(a102->hash,error))<<error;
    const auto [header,bytes]=ForkSibling(*first);ASSERT_TRUE(f.Submit(bytes).connected);
    auto* selected=f.f.service->GetActiveTip();ASSERT_EQ(selected->hash,header.GetHash());
    ASSERT_TRUE(f.f.service->ReconsiderBlock(a102->hash,error))<<error;
    ASSERT_TRUE(f.Submit(second->WireBytes()).retained());
    auto plan=ShieldedStateStartupTestAccess::CaptureActivationPlan(*f.f.service);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::CompleteActivationPlan(*f.f.service,plan));
    const auto events=observer->event_count,plans=observer->plan_count;
    const auto hash=second->Header().GetHash();
    {
        auto selected_owner=f.f.service->AcquireBlockIngressActivationLock();
        // A serialized local archival replacement through actual append and
        // metadata APIs. Header/hash/work and the captured graph are unchanged.
        // This is not a race or a synchronization-removal control.
        const auto position=f.files->writeBlockBytes(hash,{bad.begin(),bad.end()});ASSERT_TRUE(position.ok());
        auto meta=f.f.db.getHeaderMetadata(hash);ASSERT_TRUE(meta.ok());
        meta->file_number=position->file_number;meta->data_pos=position->offset;meta->data_size=position->size;
        ASSERT_EQ(f.f.db.putHeaderMetadata(f.f.token,hash,*meta),Status::Ok);
        const auto body=ReadRuntimeBlockUnderLock(f.f.db,f.files.get(),hash,103);
        ASSERT_TRUE(body.ok());EXPECT_EQ(body->Orchard().WireBytes(),bad);
    }
    ShieldedStateStartupTestAccess::ApplyActivationPlan(*f.f.service,plan);
    EXPECT_EQ(f.f.service->GetActiveTip(),selected);EXPECT_EQ(observer->event_count,events);
    EXPECT_EQ(observer->plan_count,plans);EXPECT_EQ(f.f.db.getTip()->hash,selected->hash);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
}

#endif
} // namespace dinero
