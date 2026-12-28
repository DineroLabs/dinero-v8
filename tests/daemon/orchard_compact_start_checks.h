#pragma once
#ifdef DINERO_TEST_ORCHARD_ORIGIN
#include "dinero/daemon/block_acceptor.h"
namespace {
struct CompactServiceStartFixture {
    std::shared_ptr<CompactStartupFixture> storage=std::make_shared<CompactStartupFixture>();
    DaemonContext* previous=DaemonContext::instance();
    DaemonContext context;
    std::shared_ptr<ChainstateService> service;
    std::shared_ptr<CompactTransitionNotices> notices=std::make_shared<CompactTransitionNotices>();
    std::shared_ptr<consensus::HeaderChainSelector> selector;
    std::optional<BlockHeader> competing_header;
    std::optional<BlockHeader> branch_child_header;
    explicit CompactServiceStartFixture(bool boundary=false,bool competing_sibling=false) {
        if(boundary)RestoreCompactAuditBoundary(*storage);
        if(competing_sibling) {
            auto sibling=storage->second->Header();
            sibling.merkle_root=uint256::FromHexUnsafe(std::string(64,'a'));
            competing_header=OrchardAdmissionFixture::SolveHeader(sibling);
            OrchardAdmissionFixture::Require(AddBlockIndex(*competing_header,storage->second->Height())!=nullptr);
            auto child=sibling;
            child.prev_block_hash=competing_header->GetHash();
            child.timestamp+=120;
            child.merkle_root=uint256::FromHexUnsafe(std::string(64,'b'));
            branch_child_header=OrchardAdmissionFixture::SolveHeader(child);
            OrchardAdmissionFixture::Require(AddBlockIndex(*branch_child_header,storage->second->Height()+1)!=nullptr);
        }
        Open();
    }
    void Open() {
        GetConfig().utreexo_stateless=true;ConfigureCompactServiceContext(context,*storage);
        service=std::make_shared<ChainstateService>();context.chainstate=service;
        DaemonContext::setInstance(&context);
        service->setOwnedChainDB(std::shared_ptr<ChainDB>(storage,&storage->reopened));
        OrchardAdmissionFixture::Require(service->Init(context));
        selector=CompactBindingSelector(*storage);
        if(competing_header)OrchardAdmissionFixture::Require(selector->AddHeader(*competing_header));
        if(branch_child_header)OrchardAdmissionFixture::Require(selector->AddHeader(*branch_child_header));
        service->setHeaderChainSelector(selector);
        service->setRuntimeBlockNotifications(notices);
    }
    std::filesystem::path WalletPath()const{return storage->f.path/"flatfiles"/"blockchain"/"utxo";}
    void Closed()const {
        EXPECT_FALSE(service->IsStarted());EXPECT_EQ(service->GetActiveTip(),nullptr);
        EXPECT_EQ(service->utxoIndex(),nullptr);EXPECT_EQ(service->GetConsensusUTXOSet(),nullptr);
        EXPECT_THROW((void)ChainstateService::AcquireWalletIndexUse(service),std::exception);
        EXPECT_FALSE(ChainstateService::AcquireBlockIngressUse(service));
    }
    void Close(){service->Stop();context.chainstate.reset();service.reset();BlockAcceptor::SetContext(previous);}
    ~CompactServiceStartFixture(){if(service)Close();DaemonContext::setInstance(previous);}
};
}
TEST(OrchardCompactStart, ActualStartAndReopenKeepCompactAuthority) {
    CompactServiceStartFixture f;const auto rows=f.storage->Rows();const auto archives=f.storage->ArchiveBytes();
    f.Closed();ASSERT_TRUE(f.service->Start());ASSERT_TRUE(f.service->IsStarted());
    EXPECT_TRUE(f.service->IsHealthy());EXPECT_EQ(f.service->GetConsensusUTXOSet(),nullptr);
    EXPECT_EQ(f.service->GetActiveTip()->hash,f.storage->second->Header().GetHash());
    ASSERT_NE(f.service->utxoIndex(),nullptr);
    {auto wallet=ChainstateService::AcquireWalletIndexUse(f.service);ASSERT_TRUE(wallet);}
    {auto ingress=ChainstateService::AcquireBlockIngressUse(f.service);ASSERT_TRUE(ingress);}
    EXPECT_FALSE(f.service->Start());EXPECT_TRUE(f.service->IsStarted());
    EXPECT_EQ(f.storage->Rows(),rows);EXPECT_EQ(f.storage->ArchiveBytes(),archives);
    f.Close();f.storage->reopened.close();ASSERT_EQ(f.storage->reopened.init(f.storage->f.path),Status::Ok);
    f.Open();f.Closed();ASSERT_TRUE(f.service->Start());
    EXPECT_EQ(f.storage->Rows(),rows);EXPECT_EQ(f.storage->ArchiveBytes(),archives);
}
// A check prepared for another block than the current one has to be prepared
// again. It says nothing about the saved data, so the node keeps running.
TEST(OrchardCompactStart, CheckPreparedForAnotherBlockIsOnlyRefused) {
    CompactServiceStartFixture f;ASSERT_TRUE(f.service->Start());const auto rows=f.storage->Rows();
    EXPECT_FALSE(OrchardCompactTransitionTestAccess::AcceptsUnprovedTip(*f.service));
    EXPECT_FALSE(f.service->IsInSafeMode());EXPECT_TRUE(f.service->IsHealthy());
    EXPECT_EQ(f.storage->Rows(),rows);
}
TEST(OrchardCompactStart, CompetingHeaderDoesNotDisplaceSelectedTipAcrossServiceReopen) {
    CompactServiceStartFixture f(false,true);
    const auto sibling_hash=f.competing_header->GetHash();
    const auto child_hash=f.branch_child_header->GetHash();
    const auto selected_hash=f.storage->second->Header().GetHash();
    const auto parent_hash=f.storage->first->Header().GetHash();
    const auto check_graph=[&] {
        const auto* sibling=FindBlockIndex(sibling_hash);
        const auto* child=FindBlockIndex(child_hash);
        const auto* selected=FindBlockIndex(selected_hash);
        const auto* parent=FindBlockIndex(parent_hash);
        ASSERT_NE(sibling,nullptr);ASSERT_NE(child,nullptr);ASSERT_NE(selected,nullptr);ASSERT_NE(parent,nullptr);
        EXPECT_EQ(sibling->pprev,parent);
        EXPECT_EQ(child->pprev,sibling);
        EXPECT_EQ(sibling->prev_hash,parent_hash);
        EXPECT_EQ(child->prev_hash,sibling_hash);
        EXPECT_EQ(sibling->height,selected->height);
        EXPECT_EQ(sibling->chainwork,selected->chainwork);
        EXPECT_EQ(child->height,selected->height+1);
        EXPECT_EQ(sibling->status&BLOCK_HAVE_DATA,0u);
        EXPECT_EQ(child->status&BLOCK_HAVE_DATA,0u);
        EXPECT_TRUE(f.storage->reopened.getHeaderMetadata(selected_hash).ok());
        EXPECT_FALSE(f.storage->reopened.getHeaderMetadata(sibling_hash).ok());
        EXPECT_FALSE(f.storage->reopened.getHeaderMetadata(child_hash).ok());
        EXPECT_EQ(std::count(parent->children.begin(),parent->children.end(),sibling),1);
        EXPECT_EQ(std::count(sibling->children.begin(),sibling->children.end(),child),1);
        // The higher-work header-only branch wins header selection. The
        // body-backed candidate set must still select the durable compact tip.
        ASSERT_NE(f.selector,nullptr);
        const auto best_header=f.selector->GetBestHeaderValue();
        ASSERT_TRUE(best_header.has_value());
        EXPECT_EQ(best_header->hash,child_hash);
        EXPECT_EQ(GetBestCandidate(),selected);
    };
    check_graph();
    f.Closed();ASSERT_TRUE(f.service->Start());
    ASSERT_NE(f.service->GetActiveTip(),nullptr);
    EXPECT_EQ(f.service->GetActiveTip()->hash,selected_hash); // Durable body-backed selection.
    check_graph();

    // Reopen the service and ChainDB in this process; the global graph stays
    // alive. A fresh-process graph rebuild is covered by separate startup tests.
    f.Close();f.storage->reopened.close();
    ASSERT_EQ(f.storage->reopened.init(f.storage->f.path),Status::Ok);
    f.Open();f.Closed();check_graph();
    ASSERT_TRUE(f.service->Start());ASSERT_NE(f.service->GetActiveTip(),nullptr);
    EXPECT_EQ(f.service->GetActiveTip()->hash,selected_hash);
    check_graph();
}
TEST(OrchardCompactStart, MissingCompositionAndWrongValidationPolicyRefuseThenRetry) {
    CompactServiceStartFixture f;
    f.service->setRuntimeBlockNotifications(nullptr);EXPECT_FALSE(f.service->Start());f.Closed();
    EXPECT_FALSE(std::filesystem::exists(f.WalletPath()));
    f.service->setRuntimeBlockNotifications(f.notices);
    DaemonContext::setInstance(f.previous);EXPECT_FALSE(f.service->Start());f.Closed();
    DaemonContext::setInstance(&f.context);
    f.service->setValidationMode(consensus::ValidationMode::STATEFUL);EXPECT_FALSE(f.service->Start());f.Closed();
    f.service->setValidationMode(consensus::ValidationMode::STATELESS);ASSERT_TRUE(f.service->Start());
}
TEST(OrchardCompactStart, InvalidDurableTipRefusesBeforeWalletOpen) {
    CompactServiceStartFixture f;const auto before=f.storage->reopened.getValidatedTip();ASSERT_TRUE(before.ok());
    ASSERT_EQ(f.storage->reopened.setValidatedTip(f.storage->f.token,f.storage->first->Header().GetHash(),f.storage->first->Height()),Status::Ok);
    EXPECT_FALSE(f.service->Start());f.Closed();EXPECT_FALSE(std::filesystem::exists(f.WalletPath()));
    ASSERT_EQ(f.storage->reopened.setValidatedTip(f.storage->f.token,before->hash,before->height),Status::Ok);
    ASSERT_TRUE(f.service->Start());
}
TEST(OrchardCompactStart, WalletOpenFailureDoesNotPublish) {
    CompactServiceStartFixture f;
    ASSERT_TRUE(std::filesystem::create_directories(f.WalletPath().parent_path()));
    ASSERT_TRUE(std::filesystem::create_directory(f.WalletPath()));
    const auto rows=f.storage->Rows();const auto archives=f.storage->ArchiveBytes();
    EXPECT_FALSE(f.service->Start());f.Closed();
    EXPECT_EQ(f.storage->Rows(),rows);EXPECT_EQ(f.storage->ArchiveBytes(),archives);
    ASSERT_TRUE(std::filesystem::remove(f.WalletPath()));ASSERT_TRUE(f.service->Start());
}
TEST(OrchardCompactStart, LegacyRecoveryMarkersRemainIntactAndRefuse) {
    CompactServiceStartFixture f;std::filesystem::create_directories(f.WalletPath().parent_path());
    const auto rows=f.storage->Rows();const auto archives=f.storage->ArchiveBytes();
    for(const std::string key:{"reorg_in_progress","incomplete_reorg_recovery_tip","wallet_snapshot_recovery_base_height","assumeutxo_active","assumeutxo_lifecycle_state","assumeutxo_untracked_startup_key"}) {
        {dinero::UTXOIndex index(f.WalletPath().string());ASSERT_TRUE(index.Initialize());ASSERT_TRUE(index.SetMetadata(key,"preserve"));}
        EXPECT_FALSE(f.service->Start());f.Closed();
        {dinero::UTXOIndex index(f.WalletPath().string());ASSERT_TRUE(index.Initialize());EXPECT_EQ(index.GetMetadata(key),"preserve");ASSERT_TRUE(index.DeleteMetadata(key));}
    }
    EXPECT_EQ(f.storage->Rows(),rows);EXPECT_EQ(f.storage->ArchiveBytes(),archives);
    ASSERT_TRUE(f.service->Start());
}
TEST(OrchardCompactStart, ActivationBoundaryStartsWithoutFullCoins) {
    CompactServiceStartFixture f(true);const auto rows=f.storage->Rows();const auto archives=f.storage->ArchiveBytes();
    ASSERT_TRUE(f.service->Start());EXPECT_EQ(f.service->GetActiveTip()->hash,f.storage->parent->hash);
    EXPECT_EQ(f.service->GetConsensusUTXOSet(),nullptr);EXPECT_TRUE(f.service->IsStarted());
    EXPECT_EQ(f.storage->Rows(),rows);EXPECT_EQ(f.storage->ArchiveBytes(),archives);
}
TEST(OrchardCompactStart, MetadataAbsenceChecksSqlErrorsAndBorrowedTransaction) {
    CompactServiceStartFixture f;std::filesystem::create_directories(f.WalletPath().parent_path());
    dinero::UTXOIndex index(f.WalletPath().string());ASSERT_TRUE(index.Initialize());
    ASSERT_TRUE(index.SetMetadata("unrelated","preserve"));
    EXPECT_NO_THROW(index.RequireMetadataAbsent({"reorg_in_progress","assumeutxo_active"}));
    EXPECT_TRUE(index.ReadAssumedStartupMetadata().empty());
    ASSERT_TRUE(index.SetMetadata("assumeutxo_unknown_guard","retain"));
    EXPECT_EQ(index.ReadAssumedStartupMetadata(),(std::map<std::string,std::string>{{"assumeutxo_unknown_guard","retain"}}));
    ASSERT_TRUE(index.DeleteMetadata("assumeutxo_unknown_guard"));
    ASSERT_TRUE(index.BeginTransaction());
    EXPECT_THROW(index.RequireMetadataAbsent({"reorg_in_progress"}),std::exception);
    EXPECT_THROW(index.ReadAssumedStartupMetadata(),std::exception);
    ASSERT_TRUE(index.SetMetadata("borrowed","retain transaction"));
    ASSERT_TRUE(index.RollbackTransaction());EXPECT_FALSE(index.GetMetadata("borrowed"));
    EXPECT_EQ(index.GetMetadata("unrelated"),"preserve");
    // path::c_str() is const wchar_t* on Windows; sqlite3_open takes UTF-8.
    sqlite3* raw=nullptr;ASSERT_EQ(sqlite3_open(f.WalletPath().string().c_str(),&raw),SQLITE_OK);
    std::unique_ptr<sqlite3,decltype(&sqlite3_close)> connection(raw,sqlite3_close);
    ASSERT_EQ(sqlite3_exec(raw,"DROP TABLE utxo_metadata",nullptr,nullptr,nullptr),SQLITE_OK);
    EXPECT_THROW(index.RequireMetadataAbsent({"reorg_in_progress"}),std::exception);
    EXPECT_THROW(index.ReadAssumedStartupMetadata(),std::exception);
    f.Closed();
}
#endif
