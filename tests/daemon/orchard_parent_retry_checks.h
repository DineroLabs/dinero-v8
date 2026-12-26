#pragma once
#ifdef DINERO_TEST_ORCHARD_ORIGIN
TEST(OrchardParentRetry, RootMaintenanceConsumesRecursiveRequestWithValidatedHeaders) {
    CanonicalPoolFixture f;const auto built=f.Build();ASSERT_TRUE(built);
    auto* next=RetainActivationCandidate(f,*built);
    {
        auto caller=f.f.service->AcquireBlockIngressActivationLock();
        f.f.service->ActivateBestChain();
        ASSERT_EQ(ShieldedStateStartupTestAccess::ParentRetryCandidate(*f.f.service),next->hash);
        f.f.service->PumpReplayMetadataRecovery();
        EXPECT_TRUE(caller.owns_lock());EXPECT_EQ(f.f.service->GetActiveTip(),f.parent);
        EXPECT_EQ(f.notices->published,0u);f.f.CheckUnpublished();
    }
    // Call the real public stateful maintenance entry. Keep its real header
    // owner: the connector validates both parent and child against it.
    // P2P's height-gated safety-net caller is not invoked by this case.
    f.f.service->PumpReplayMetadataRecovery();
    EXPECT_EQ(f.f.service->GetActiveTip(),next);EXPECT_EQ(f.notices->published,1u);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
    ShieldedStateStartupTestAccess::PumpParentRetryAt(*f.f.service,std::chrono::steady_clock::now());
    EXPECT_FALSE(ShieldedStateStartupTestAccess::ParentRetryCandidate(*f.f.service));
    EXPECT_EQ(f.notices->published,1u);
}
TEST(OrchardParentRetry, FailedReplaySurvivesCooldownAndRetriesAfterRepair) {
    CanonicalPoolFixture f;const auto built=f.Build();ASSERT_TRUE(built);
    auto* next=RetainActivationCandidate(f,*built);
    auto changed=f.f.blocks.front();changed.vtx.front().vout.front().value=AmountUna::Una(1);
    ASSERT_EQ(f.f.db.putBlock(f.f.token,changed.GetHash(),changed),Status::Ok);
    f.f.service->ActivateBestChain();
    f.f.service->PumpReplayMetadataRecovery();
    ASSERT_EQ(ShieldedStateStartupTestAccess::ParentRetryCandidate(*f.f.service),next->hash);
    EXPECT_EQ(f.f.service->GetActiveTip(),f.parent);EXPECT_EQ(f.notices->published,0u);
    f.f.CheckUnpublished();EXPECT_EQ(next->status&(BLOCK_FAILED_VALID|BLOCK_FAILED_CHILD),0u);
    const auto due=ShieldedStateStartupTestAccess::ParentRetryAfter(*f.f.service);
    EXPECT_GT(due,std::chrono::steady_clock::now());  // an attempt that led nowhere does wait
    ASSERT_EQ(f.f.db.putBlock(f.f.token,f.f.blocks.front().GetHash(),f.f.blocks.front()),Status::Ok);
    // Sequential controlled-clock boundary; no sleeps, threads or removed locks.
    ShieldedStateStartupTestAccess::PumpParentRetryAt(*f.f.service,due-std::chrono::milliseconds(1));
    EXPECT_EQ(f.f.service->GetActiveTip(),f.parent);EXPECT_EQ(f.notices->published,0u);
    EXPECT_EQ(ShieldedStateStartupTestAccess::ParentRetryAfter(*f.f.service),due);
    ShieldedStateStartupTestAccess::PumpParentRetryAt(*f.f.service,due);
    EXPECT_EQ(f.f.service->GetActiveTip(),next);EXPECT_EQ(f.notices->published,1u);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.f.service));
    // An attempt that brought more work leaves no wait for the next switch.
    EXPECT_EQ(ShieldedStateStartupTestAccess::ParentRetryAfter(*f.f.service),std::chrono::steady_clock::time_point{});
}
// While another thread prepares a switch, this one cannot try. That is no failed
// attempt, and the next step must not have to wait for it.
TEST(OrchardParentRetry, AnAttemptThatCouldNotStartLeavesNoWait) {
    CanonicalPoolFixture f;const auto built=f.Build();ASSERT_TRUE(built);
    auto* next=RetainActivationCandidate(f,*built);
    {
        auto caller=f.f.service->AcquireBlockIngressActivationLock();
        f.f.service->ActivateBestChain();
    }
    ASSERT_EQ(ShieldedStateStartupTestAccess::ParentRetryCandidate(*f.f.service),next->hash);
    {
        const auto busy=ShieldedStateStartupTestAccess::HoldActivationPreparation(*f.f.service);
        std::thread([&]{f.f.service->PumpReplayMetadataRecovery();}).join();
    }
    ASSERT_EQ(f.f.service->GetActiveTip(),f.parent);
    f.f.service->PumpReplayMetadataRecovery();
    EXPECT_EQ(f.f.service->GetActiveTip(),next);
}
TEST(OrchardParentRetry, RemovedCandidateRetiresRequestWithoutEffects) {
    CanonicalPoolFixture f;const auto built=f.Build();ASSERT_TRUE(built);
    auto* next=RetainActivationCandidate(f,*built);
    {
        auto caller=f.f.service->AcquireBlockIngressActivationLock();
        f.f.service->ActivateBestChain();
    }
    ASSERT_EQ(ShieldedStateStartupTestAccess::ParentRetryCandidate(*f.f.service),next->hash);
    f.f.service->RemoveCandidate(next);
    f.f.service->PumpReplayMetadataRecovery();
    EXPECT_FALSE(ShieldedStateStartupTestAccess::ParentRetryCandidate(*f.f.service));
    EXPECT_EQ(f.f.service->GetActiveTip(),f.parent);EXPECT_EQ(f.notices->published,0u);
    EXPECT_EQ(next->status&(BLOCK_FAILED_VALID|BLOCK_FAILED_CHILD),0u);f.f.CheckUnpublished();
}
TEST(OrchardParentRetry, MissingHeaderOwnerPreservesCandidateAndRequest) {
    CanonicalPoolFixture f;const auto built=f.Build();ASSERT_TRUE(built);
    auto* next=RetainActivationCandidate(f,*built);
    {
        auto caller=f.f.service->AcquireBlockIngressActivationLock();
        f.f.service->ActivateBestChain();
    }
    // Reproduce the earlier fixture's unavailable required owner explicitly as
    // a refusal case. Production checks must remain intact.
    f.f.service->setHeaderChainSelector(nullptr);
    f.f.service->PumpReplayMetadataRecovery();
    EXPECT_EQ(f.f.service->GetActiveTip(),f.parent);EXPECT_EQ(f.notices->published,0u);
    EXPECT_EQ(ShieldedStateStartupTestAccess::ParentRetryCandidate(*f.f.service),next->hash);
    EXPECT_EQ(next->status&(BLOCK_FAILED_VALID|BLOCK_FAILED_CHILD),0u);
    EXPECT_EQ(f.f.ingress->mempool().size(),1u);f.f.CheckUnpublished();
}
#endif
