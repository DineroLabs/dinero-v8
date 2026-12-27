#pragma once
#include "daemon/runtime_delivery_worker.h"
namespace dinero {
namespace {
using DeliveryWorker=RuntimeDeliveryWorker;
DeliveryWorker::Limits DeliveryWorkerFixtureLimits(size_t batch=1) {
    return {batch,std::chrono::minutes(1)};
}
template<typename Predicate> DeliveryWorker::Report WaitDeliveryWorker(DeliveryWorker& worker,Predicate predicate) {
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
    for(;;) {
        const auto report=worker.Snapshot();if(predicate(report))return report;
        if(std::chrono::steady_clock::now()>=deadline)throw std::runtime_error("patched delivery worker did not produce required report");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}
}
TEST(RuntimeDeliveryWorker, RequiredOwnersLimitsAndActualUnavailableSource) {
    EXPECT_THROW(DeliveryWorker({},{}),std::invalid_argument);
    auto source=std::make_shared<ChainstateService>();
    EXPECT_THROW(DeliveryWorker(source,{},DeliveryWorkerFixtureLimits(0)),std::invalid_argument);
    EXPECT_THROW(DeliveryWorker(source,{},DeliveryWorkerFixtureLimits(1025)),std::invalid_argument);
    DeliveryWorker worker(source,{},DeliveryWorkerFixtureLimits());
    EXPECT_FALSE(worker.Snapshot().running);worker.RequestReplay();worker.Start();
    EXPECT_THROW(worker.Start(),std::logic_error);
    auto report=WaitDeliveryWorker(worker,[](const auto& r){return r.slices>0;});
    EXPECT_TRUE(report.source_deferred);EXPECT_FALSE(report.reorg_eof);
    EXPECT_EQ(report.wallet,DeliveryWorker::WalletOutcome::ExplicitlyAbsent);
    EXPECT_FALSE(report.wallet_head);EXPECT_EQ(report.after_intent.sequence,0u);
    worker.Stop();EXPECT_FALSE(worker.Snapshot().running);EXPECT_NO_THROW(worker.Stop());
    worker.Start();report=WaitDeliveryWorker(worker,[](const auto& r){return r.slices>0;});
    EXPECT_TRUE(report.source_deferred);worker.Stop();
}
TEST(RuntimeDeliveryWorker, HistoricalWalletNoLogAndStoppedOwnerRemainDistinct) {
    CanonicalRecoveryHistoricalFixture f;DeliveryWorker worker(f.source,f.wallet,DeliveryWorkerFixtureLimits());
    worker.Start();auto report=WaitDeliveryWorker(worker,[](const auto& r){return r.slices>0;});worker.Stop();
    EXPECT_EQ(report.wallet,DeliveryWorker::WalletOutcome::NoLog);EXPECT_FALSE(report.wallet_head);
    EXPECT_EQ(f.wallet->getCurrentWalletName(),"historical-recovery");
    f.wallet->Stop();worker.Start();report=WaitDeliveryWorker(worker,[](const auto& r){return r.slices>0;});worker.Stop();
    EXPECT_EQ(report.wallet,DeliveryWorker::WalletOutcome::Deferred);EXPECT_FALSE(report.wallet_head);
}
#ifdef DINERO_TEST_ORCHARD_ORIGIN
TEST(RuntimeDeliveryWorker, ActivationParentStartupLeavesReplayToActualWorker) {
    CanonicalRecoveryFixture f;
    ASSERT_EQ(f.f.service->getBlockHeight()+1,Params().orchard_activation_height);
    ASSERT_FALSE(ShieldedStateStartupTestAccess::HasBoundaryCache(*f.f.service));
    const auto rows=ChainDBTransactionReadTestPeer::HandoffRows(f.f.db);
    ASSERT_TRUE(f.wallet->Start());
    // Startup must return without running the independent historical replay.
    EXPECT_FALSE(ShieldedStateStartupTestAccess::HasBoundaryCache(*f.f.service));
    DeliveryWorker worker(f.f.service,f.wallet,DeliveryWorkerFixtureLimits());worker.Start();
    const auto report=WaitDeliveryWorker(worker,[](const auto& r){return r.slices>0;});worker.Stop();
    EXPECT_EQ(report.wallet,DeliveryWorker::WalletOutcome::NoLog);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::HasBoundaryCache(*f.f.service));
    EXPECT_EQ(ChainDBTransactionReadTestPeer::HandoffRows(f.f.db),rows);
    const auto page=f.f.service->getRuntimeDeliveryPage({},1);ASSERT_TRUE(page.ok());
    EXPECT_EQ((*page)->head.sequence,0u);EXPECT_TRUE((*page)->events.empty());
}
TEST(RuntimeDeliveryWorker, StartupAndRestartRecoverEncryptedEarnedWalletPrefix) {
    CanonicalRecoveryFixture f(true);f.MineAndAdopt();
    DeliveryWorker worker(f.f.service,f.wallet,DeliveryWorkerFixtureLimits());worker.Start();
    auto report=WaitDeliveryWorker(worker,[](const auto& r){return r.slices>0;});worker.Stop();
    ASSERT_EQ(report.wallet,DeliveryWorker::WalletOutcome::AppliedPrefix);ASSERT_TRUE(report.wallet_head);
    EXPECT_EQ(report.wallet_head->sequence,1u);EXPECT_EQ(f.ReadAccount().account.Scan().BalanceUna(),500000u);
    EXPECT_EQ(f.ReadAccount().account.Delivery().sequence,1u);
    f.MineEmpty();{auto use=WalletService::AcquireWalletUse(f.wallet);use->Wallet().lockWallet();}
    worker.Start();report=WaitDeliveryWorker(worker,[](const auto& r){return r.slices>0;});worker.Stop();
    EXPECT_EQ(report.wallet,DeliveryWorker::WalletOutcome::Deferred);EXPECT_FALSE(report.wallet_head);
    {auto use=WalletService::AcquireWalletUse(f.wallet);use->Wallet().unlockWallet("canonical-fixture-pass",0);}
    worker.Start();report=WaitDeliveryWorker(worker,[](const auto& r){return r.slices>0;});worker.Stop();
    ASSERT_EQ(report.wallet,DeliveryWorker::WalletOutcome::AppliedPrefix);ASSERT_TRUE(report.wallet_head);
    EXPECT_EQ(report.wallet_head->sequence,2u);EXPECT_EQ(f.ReadAccount().account.Delivery().sequence,2u);
    EXPECT_EQ(f.ReadAccount().account.Scan().BalanceUna(),500000u);
}
TEST(RuntimeDeliveryWorker, MissingBaselineRemainsDeferredWithoutEnrollment) {
    CanonicalRecoveryFixture f;f.EnrollAccount();const auto keys=f.Keys();const auto [body,bundle]=f.Shield(keys);(void)f.Mine(body);
    DeliveryWorker worker(f.f.service,f.wallet,DeliveryWorkerFixtureLimits());worker.Start();
    const auto report=WaitDeliveryWorker(worker,[](const auto& r){return r.slices>0;});worker.Stop();
    EXPECT_EQ(report.wallet,DeliveryWorker::WalletOutcome::Deferred);EXPECT_FALSE(report.wallet_head);
    EXPECT_EQ(f.ReadAccount().account.Delivery().sequence,0u);
    auto use=WalletService::AcquireWalletUse(f.wallet);auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
    const auto session=use->Wallet().AcquireDatabaseLease()->Session();
    // No imported completed owner: Orchard-only routing must be explicitly
    // absent, never a fallback around this correctly missing mixed baseline.
    const auto orchard=f.f.service->resumeRuntimeImportedOrchardRecovery(use->Wallet(),index->Index(),session);
    ASSERT_TRUE(orchard.ok());EXPECT_FALSE(*orchard);
    EXPECT_FALSE(RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session));
    EXPECT_FALSE(RuntimeIndexDelivery::ReadForWallet(use->Wallet(),index->Index(),session));
}
TEST(RuntimeDeliveryWorker, FullArchiveV2LegacyWalletRefusesWithoutOriginReplay) {
    CanonicalRecoveryFixture f(false,false);
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet(); // A real typed Orchard source behind old H101.
    // F9: periodic and explicit wakes reach the Core refusal before any
    // enrollment or origin replay; the material limit is never reached.
    DeliveryWorker::Limits limits{1,std::chrono::milliseconds(20),1};
    DeliveryWorker worker(f.f.service,f.wallet,limits);
    worker.Start();
    const auto first=WaitDeliveryWorker(worker,[](const auto& r){
        return r.wallet_recovery_attempts>=1 && r.slices>0;
    });
    EXPECT_EQ(first.wallet,DeliveryWorker::WalletOutcome::Deferred);
    const auto periodic=WaitDeliveryWorker(worker,[&](const auto& r){return r.slices>=first.slices+3;});
    EXPECT_EQ(periodic.wallet,DeliveryWorker::WalletOutcome::Deferred);
    worker.RequestReplay();
    const auto explicit_wake=WaitDeliveryWorker(worker,[&](const auto& r){return r.slices>periodic.slices;});
    EXPECT_EQ(explicit_wake.wallet,DeliveryWorker::WalletOutcome::Deferred);
    worker.Stop();
    auto lease=f.wallet->get().AcquireDatabaseLease();
    EXPECT_EQ(lease->LegacyTransparentState(),WalletManager::LegacyTransparentState::Absent);
    EXPECT_TRUE(lease->UnenrolledLegacyTransparentScanHeight().has_value());
    lease.reset();
    EXPECT_FALSE(HasDeliveryIdentity(f.wallet->get()));
    EXPECT_EQ(f.wallet->get().getBlockchainHeight(),101u);
}
TEST(RuntimeDeliveryWorker, BoundedSlicesDrainRetainedPlansWithoutCallbackAndRestartFromOrigin) {
    ReorgReadmissionFixture f;const auto block=f.Build();ASSERT_TRUE(block);ASSERT_TRUE(f.Submit(block->WireBytes()).accepted());
    auto* tip=f.f.service->GetActiveTip();f.Prepare({tip});f.Prepare({tip});const auto last=f.Prepare({tip});
    const auto saved=f.IntentHead();ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,tip));
    DeliveryWorker worker(f.f.service,{},DeliveryWorkerFixtureLimits());worker.Start();
    auto report=WaitDeliveryWorker(worker,[](const auto& r){return r.reorg_eof;});worker.Stop();
    EXPECT_FALSE(report.source_deferred);EXPECT_GE(report.slices,4u);EXPECT_EQ(report.intents,3u);
    EXPECT_EQ(report.admission_attempts,3u);EXPECT_EQ(report.present_after_attempt,3u);EXPECT_EQ(report.after_intent,last);
    EXPECT_EQ(f.f.ingress->mempool().size(),1u);EXPECT_EQ(f.IntentHead(),saved);
    worker.Start();report=WaitDeliveryWorker(worker,[](const auto& r){return r.reorg_eof;});worker.Stop();
    EXPECT_EQ(report.intents,3u);EXPECT_EQ(report.admission_attempts,3u);EXPECT_EQ(report.present_after_attempt,3u);
    EXPECT_EQ(report.after_intent,last);EXPECT_EQ(f.f.ingress->mempool().size(),1u);EXPECT_EQ(f.IntentHead(),saved);
}
TEST(RuntimeDeliveryWorker, LaterCommittedPrefixIsRevisitedAfterWake) {
    ReorgReadmissionFixture f;const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).accepted());
    auto* lower=f.f.service->GetActiveTip();BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);ASSERT_TRUE(f.Submit(second->WireBytes()).accepted());
    auto* upper=f.f.service->GetActiveTip();const auto retained=f.Prepare({upper,lower});const auto saved=f.IntentHead();
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,upper));
    DeliveryWorker worker(f.f.service,{},DeliveryWorkerFixtureLimits());worker.Start();
    auto report=WaitDeliveryWorker(worker,[](const auto& r){return r.reorg_eof;});
    EXPECT_EQ(report.after_intent,retained);EXPECT_EQ(report.intents,1u);EXPECT_EQ(report.admission_attempts,0u);
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,lower));
    const auto prior_slices=report.slices;worker.RequestReplay();
    report=WaitDeliveryWorker(worker,[&](const auto& r){return r.reorg_eof&&r.slices>prior_slices;});worker.Stop();
    EXPECT_EQ(report.after_intent,retained);EXPECT_EQ(report.admission_attempts,1u);EXPECT_EQ(report.present_after_attempt,1u);
    EXPECT_EQ(f.f.ingress->mempool().size(),1u);EXPECT_EQ(f.IntentHead(),saved);
}
// Two plans, the first of which undid the higher block. Every pass reads both
// again until the chain is above that block; then neither record is touched.
TEST(RuntimeDeliveryWorker, SettledPlansAreNotReadAgain) {
    ReorgReadmissionFixture f;const auto first=f.Build();ASSERT_TRUE(first);ASSERT_TRUE(f.Submit(first->WireBytes()).accepted());
    auto* lower=f.f.service->GetActiveTip();BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto second=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(second);ASSERT_TRUE(f.Submit(second->WireBytes()).accepted());
    auto* upper=f.f.service->GetActiveTip();f.Prepare({upper,lower});
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,upper));const auto last=f.Prepare({lower});
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,lower));
    auto limits=DeliveryWorkerFixtureLimits();limits.settled_after_blocks=1;
    DeliveryWorker worker(f.f.service,{},limits);worker.Start();
    auto report=WaitDeliveryWorker(worker,[](const auto& r){return r.reorg_eof;});EXPECT_EQ(report.intents,2u);
    const auto pass=[&]{
        const auto before=worker.Snapshot().slices;worker.RequestReplay();
        report=WaitDeliveryWorker(worker,[&](const auto& r){return r.reorg_eof&&r.slices>before;});
        EXPECT_FALSE(report.source_deferred);EXPECT_EQ(report.after_intent,last);return report.intents;
    };
    EXPECT_EQ(pass(),2u);
    ASSERT_TRUE(f.Submit(first->WireBytes()).accepted());EXPECT_EQ(pass(),2u);
    ASSERT_TRUE(f.Submit(second->WireBytes()).accepted());EXPECT_EQ(pass(),2u);EXPECT_EQ(pass(),2u);
    const auto third=assembler.CreateOrchardBlock(OrchardMiningPayout);ASSERT_TRUE(third);ASSERT_TRUE(f.Submit(third->WireBytes()).accepted());
    EXPECT_EQ(pass(),2u);
    // Damaged records show that they are not read: a read of either would defer the pass.
    for(const char* number:{"0000000000000001","0000000000000002"}) {
        const std::string key=std::string("runtime_reorg_intent:v1:record:")+number;std::string bytes;
        ASSERT_EQ(f.f.db.getRaw(key,bytes),Status::Ok);bytes.back()^=1;
        auto selected=f.f.service->AcquireBlockIngressActivationLock();const auto token=ChainWriteToken::CreateForTesting();
        rocksdb::WriteBatch batch;batch.Put(key,bytes);ASSERT_EQ(f.f.db.writeBatch(token,std::move(batch),true),Status::Ok);
    }
    EXPECT_EQ(pass(),0u);
    // No request and no retry is due, so nothing runs.
    const auto slices=worker.Snapshot().slices;std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(worker.Snapshot().slices,slices);worker.Stop();
}
// One of its payments lost its coin to a payment that is not deep yet: the plan
// is read until that is decided, by whichever worker runs then.
TEST(RuntimeDeliveryWorker, APlanIsNotSettledBeforeItsLostPaymentsAreKnown) {
    ReorgReadmissionFixture f;const auto block=f.Build();ASSERT_TRUE(block);ASSERT_TRUE(f.Submit(block->WireBytes()).accepted());
    auto* tip=f.f.service->GetActiveTip();f.Prepare({tip});
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,tip));
    std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(tip->hash,error,false))<<error;
    const OutPoint point(f.f.blocks[1].vtx.front().GetTxid(),0);
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto mine=[&]{const auto next=assembler.CreateOrchardBlock(OrchardMiningPayout);return next&&f.Submit(next->WireBytes()).accepted();};
    ASSERT_TRUE(mine());ASSERT_TRUE(mine());
    ASSERT_TRUE(f.f.ingress->SubmitBody(MempoolTransaction(SelectionSpend(f.f,point,f.f.replay->ProvenUtxos().at(point),200000)),TxOrigin::INTERNAL).accepted());
    ASSERT_TRUE(mine());
    auto limits=DeliveryWorkerFixtureLimits();limits.settled_after_blocks=2;
    DeliveryWorker worker(f.f.service,{},limits);worker.Start();
    auto report=WaitDeliveryWorker(worker,[](const auto& r){return r.reorg_eof;});EXPECT_EQ(report.intents,1u);
    const auto pass=[&]{
        const auto before=worker.Snapshot().slices;worker.RequestReplay();
        return WaitDeliveryWorker(worker,[&](const auto& r){return r.reorg_eof&&r.slices>before;}).intents;
    };
    EXPECT_EQ(pass(),1u);EXPECT_EQ(pass(),1u);
    ASSERT_TRUE(mine());EXPECT_EQ(pass(),1u);EXPECT_EQ(pass(),0u);worker.Stop();
}
// A plan that is not settled is read again, but never for most of the time.
TEST(RuntimeDeliveryWorker, UnsettledPlansTakeASmallPartOfTheTime) {
    ReorgReadmissionFixture f;const auto block=f.Build();ASSERT_TRUE(block);ASSERT_TRUE(f.Submit(block->WireBytes()).accepted());
    auto* tip=f.f.service->GetActiveTip();for(int i=0;i<10;++i)f.Prepare({tip});
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,tip));
    auto limits=DeliveryWorkerFixtureLimits(32);limits.retry_interval=std::chrono::milliseconds(1);
    DeliveryWorker worker(f.f.service,{},limits);const auto began=std::chrono::steady_clock::now();worker.Start();
    const auto report=WaitDeliveryWorker(worker,[](const auto& r){return r.reorg_eof&&r.slices>=5;});
    const auto elapsed=std::chrono::steady_clock::now()-began;worker.Stop();
    EXPECT_EQ(report.intents,10u);EXPECT_GT(report.reorg_work.count(),0);EXPECT_LT(report.reorg_work*5,elapsed);
}
// After a block, a payment may be able to return, so the plans are read again
// without that long wait.
TEST(RuntimeDeliveryWorker, UnsettledPlansAreReadSoonAfterABlock) {
    ReorgReadmissionFixture f;const auto block=f.Build();ASSERT_TRUE(block);ASSERT_TRUE(f.Submit(block->WireBytes()).accepted());
    auto* tip=f.f.service->GetActiveTip();for(int i=0;i<20;++i)f.Prepare({tip});
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,tip));
    DeliveryWorker worker(f.f.service,{},DeliveryWorkerFixtureLimits(32));const auto began=std::chrono::steady_clock::now();worker.Start();
    auto report=WaitDeliveryWorker(worker,[](const auto& r){return r.reorg_eof;});
    for(int i=0;i<5;++i) {
        const auto before=report.slices;worker.RequestReplay();
        report=WaitDeliveryWorker(worker,[&](const auto& r){return r.reorg_eof&&r.slices>before;});
        EXPECT_EQ(report.intents,20u);
    }
    const auto elapsed=std::chrono::steady_clock::now()-began;worker.Stop();
    EXPECT_LT(elapsed,report.reorg_work*8)<<std::chrono::duration<double>(report.reorg_work).count()<<" s of work";
    std::cout<<std::chrono::duration<double>(elapsed).count()<<" s for "<<std::chrono::duration<double>(report.reorg_work).count()<<" s of work\n";
}
#endif
} // namespace dinero
