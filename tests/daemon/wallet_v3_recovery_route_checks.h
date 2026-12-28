#pragma once
#include "daemon/runtime_delivery_worker.h"
#include "storage/chain_db_wallet_view.h"
#include "assets/asset_registry.h"
#include "wallet/bip39.h"
din::Json rpc_context_wallet_listaddresses(const ExecutionContext&, const din::Json&);
din::Json rpc_context_wallet_rescanblockchain(const ExecutionContext&, const din::Json&);
din::Json rpc_context_wallet_importtaprootdescriptor(const ExecutionContext&, const din::Json&);
din::Json rpc_context_wallet_setlabel(const ExecutionContext&, const din::Json&);
din::Json rpc_context_wallet_getlabel(const ExecutionContext&, const din::Json&);
din::Json rpc_context_wallet_sendtoaddress(const ExecutionContext&, const din::Json&);
din::Json rpc_context_wallet_sendmany(const ExecutionContext&, const din::Json&);
void registerShieldedWalletMethods();
void registerV7PqWalletMethods();
#include "rpc/orchard_account_rpc.h"
#include <openssl/sha.h>

namespace dinero {

namespace {
struct V3LegacyRescanWalletState {
    sqlite3_int64 changes = 0;
    int addresses = 0;
    int watch_scripts = 0;
    int utxos = 0;
    int sync_rows = 0;
    uint32_t height = 0;
    int next_external = 0;

    bool operator==(const V3LegacyRescanWalletState&) const = default;
};

V3LegacyRescanWalletState CaptureV3LegacyRescanWalletState(WalletManager& wallet) {
    auto lease = wallet.AcquireDatabaseLease();
    auto* db = lease->Database();
    if (!db) throw std::runtime_error("v3 rescan fixture wallet database unavailable");
    const auto count = [&](const char* table) {
        const std::string sql = std::string("SELECT count(*) FROM ") + table;
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK)
            throw std::runtime_error("v3 rescan fixture count prepare failed");
        const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
        if (sqlite3_step(raw) != SQLITE_ROW)
            throw std::runtime_error("v3 rescan fixture count read failed");
        return sqlite3_column_int(raw, 0);
    };
    return {sqlite3_total_changes64(db), count("addresses"), count("watch_scripts"),
            count("utxos"), count("sync_meta"), wallet.getBlockchainHeight(),
            wallet.getNextAddressIndex()};
}
} // namespace

TEST(WalletV3RescanGate, AllEnrollmentStatesRefuseLegacyRpcAndDirectRescanWithoutWrites) {
    CanonicalRecoveryFixture f(false, true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height, 102u);

    const auto index_path = f.f.path / "v3-rescan-gate-index";
    { UTXOIndex v2(index_path.string()); ASSERT_TRUE(v2.Initialize()); }
    (void)UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    auto metadata = std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(metadata->InitializeFullArchiveV3MetadataOnly());
    {
        auto use = WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().setUTXOIndex(nullptr);
        use->Wallet().DisableLegacyRescansForFullArchiveV3();
        ASSERT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
            WalletManager::LegacyTransparentState::Absent);
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto replacement = ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
                source, std::move(original));
            (void)replacement;
        }
    } restore{*f.f.service, ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service, std::move(metadata))};

    ExecutionContext request;
    request.daemon = &f.context;
    request.walletName = "canonical-recovery";
    din::Json range(Json::arrayValue);
    range.append(102);
    range.append(102);
    auto use = WalletService::AcquireWalletUse(f.wallet);
    auto& wallet = use->Wallet();
    auto* chain_db = f.f.service->GetChainDB();
    ASSERT_NE(chain_db, nullptr);
    storage::ChainDbWalletView view(*chain_db, f.context.block_storage.get());
    const auto expect_refusal = [&](WalletManager::LegacyTransparentState state) {
        SCOPED_TRACE(static_cast<int>(state));
        EXPECT_EQ(wallet.AcquireDatabaseLease()->LegacyTransparentState(), state);
        const auto before = CaptureV3LegacyRescanWalletState(wallet);
        const auto refused = rpc_context_wallet_rescanblockchain(request, range);
        EXPECT_EQ(refused["error_code"].asString(), "wallet_v3_legacy_rescan_unavailable")
            << refused.toStyledString();
        EXPECT_TRUE(refused["rescan_blocked"].asBool());
        EXPECT_FALSE(refused.isMember("scanned_blocks"));
        EXPECT_EQ(CaptureV3LegacyRescanWalletState(wallet), before);

        EXPECT_FALSE(wallet.rescanBlockchain(102, 20, &view));
        EXPECT_EQ(CaptureV3LegacyRescanWalletState(wallet), before);

        bool producer_called = false;
        EXPECT_EQ(wallet.rescanUtxoSet([&](const auto&) { producer_called = true; }, 102), -1);
        EXPECT_FALSE(producer_called);
        EXPECT_EQ(CaptureV3LegacyRescanWalletState(wallet), before);
    };
    expect_refusal(WalletManager::LegacyTransparentState::Absent);
    ASSERT_FALSE(f.wallet->EnrollActiveLegacyTransparentWalletV3().empty());
    expect_refusal(WalletManager::LegacyTransparentState::Pending);
    std::string recovery_error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&recovery_error),
        WalletService::CanonicalRecovery::AppliedPrefix) << recovery_error;
    expect_refusal(WalletManager::LegacyTransparentState::Complete);
}

TEST(WalletV3Spend, RecoveredTransparentCoinUsesOwnedChangeAndRetainsReservationAcrossRestart) {
    CanonicalRecoveryFixture f(true, true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height, 102u);

    const auto index_path = f.f.path / "v3-spend-index";
    { UTXOIndex v2(index_path.string()); ASSERT_TRUE(v2.Initialize()); }
    (void)UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    auto metadata = std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(metadata->InitializeFullArchiveV3MetadataOnly());
    {
        auto use = WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().setUTXOIndex(nullptr);
        use->Wallet().DisableLegacyRescansForFullArchiveV3();
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto replacement = ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
                source, std::move(original));
            (void)replacement;
        }
    } restore{*f.f.service, ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service, std::move(metadata))};

    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ExecutionContext request;
    request.daemon = &f.context;
    request.walletName = "canonical-recovery";
    const auto ready_balance = rpc_context_wallet_getbalance(request, din::obj());
    ASSERT_FALSE(ready_balance.isMember("error")) << ready_balance.toStyledString();
    EXPECT_TRUE(ready_balance["send_ready"].asBool()) << ready_balance.toStyledString();
    EXPECT_EQ(ready_balance["send_scope"].asString(), "transparent_recovered_v3");
    EXPECT_GT(ready_balance["spendable"].asDouble(), 0.0);
    // HTTP requests do not name the selected wallet. The status handler must
    // pin that selection before it delegates to the balance reader.
    auto http_request = request;
    http_request.walletName.clear();
    const auto ready_status = rpc_context_wallet_getstatus(http_request, din::obj());
    ASSERT_FALSE(ready_status.isMember("error")) << ready_status.toStyledString();
    EXPECT_TRUE(ready_status["send_ready"].asBool()) << ready_status.toStyledString();
    EXPECT_EQ(ready_status["send_scope"].asString(), "transparent_recovered_v3");
    EXPECT_DOUBLE_EQ(ready_status["spendable_balance"].asDouble(),
                     ready_balance["spendable"].asDouble());
    // The status-only count is one immature mined coin in this fixture.
    // getbalance's frozen schema does not expose this diagnostic field.
    EXPECT_EQ(ready_status["immature_utxo_count"].asUInt(), 1u);
    EXPECT_FALSE(ready_balance.isMember("immature_utxo_count"));
    EXPECT_FALSE(ready_status.isMember("send_unavailable_reason"));
    auto wrong_wallet = request;
    wrong_wallet.walletName = "different-wallet";
    const auto wrong_status = rpc_context_wallet_getstatus(wrong_wallet, din::obj());
    EXPECT_EQ(wrong_status["error_code"].asString(), "wallet_balance_not_current")
        << wrong_status.toStyledString();
    EXPECT_FALSE(wrong_status.isMember("spendable_balance"));
    din::Json payment = din::obj();
    payment["address"] = OrchardMiningPayout;
    payment["amount_una"] = Json::UInt64(100000);
    payment["fee_rate"] = 1;
    payment["preview"] = true;
    ASSERT_NE(f.receive_address, OrchardMiningPayout);

    // A selected-tip change without wallet reconciliation cannot sign from
    // the old receipt, even though the ordinary coin rows still exist.
    f.MineEmpty();
    ASSERT_EQ(f.f.service->GetActiveTip()->height, 103u);
    const auto stale = rpc_context_wallet_sendtoaddress(request, payment);
    EXPECT_EQ(stale["error_code"].asString(), "wallet_balance_not_current")
        << stale.toStyledString();
    EXPECT_TRUE(f.wallet->get().getPendingPayments().empty());
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;

    // A disconnect also invalidates the selected source. The H103 wallet
    // receipt may not authorize a spend on the selected H102 branch.
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(
        *f.f.service, f.f.service->GetActiveTip()));
    ASSERT_EQ(f.f.service->GetActiveTip()->height, 102u);
    const auto reorged = rpc_context_wallet_sendtoaddress(request, payment);
    EXPECT_EQ(reorged["error_code"].asString(), "wallet_balance_not_current")
        << reorged.toStyledString();
    EXPECT_TRUE(f.wallet->get().getPendingPayments().empty());
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;

    payment["change_address"] = OrchardMiningPayout;
    const auto override_change = rpc_context_wallet_sendtoaddress(request, payment);
    EXPECT_EQ(override_change["error_code"].asString(),
        "wallet_v3_change_override_unavailable") << override_change.toStyledString();
    EXPECT_TRUE(f.wallet->get().getPendingPayments().empty());
    payment.removeMember("change_address");

    // A persisted/promoted snapshot base must not acquire the full-archive
    // signing capability merely because its current receipts still compare.
    ShieldedStateStartupTestAccess::SetRetainedSnapshotBaseForPayment(*f.f.service,1);
    const auto snapshot_balance = rpc_context_wallet_getbalance(request, din::obj());
    ASSERT_FALSE(snapshot_balance.isMember("error")) << snapshot_balance.toStyledString();
    EXPECT_FALSE(snapshot_balance["send_ready"].asBool()) << snapshot_balance.toStyledString();
    EXPECT_TRUE(snapshot_balance["spendable"].isNull()) << snapshot_balance.toStyledString();
    const auto snapshot_status = rpc_context_wallet_getstatus(request, din::obj());
    ASSERT_FALSE(snapshot_status.isMember("error")) << snapshot_status.toStyledString();
    EXPECT_FALSE(snapshot_status["send_ready"].asBool()) << snapshot_status.toStyledString();
    EXPECT_TRUE(snapshot_status["spendable_balance"].isNull()) << snapshot_status.toStyledString();
    for (const bool preview : {true, false}) {
        if (preview) payment["preview"] = true;
        else payment.removeMember("preview");
        const auto snapshot_refusal = rpc_context_wallet_sendtoaddress(request, payment);
        EXPECT_EQ(snapshot_refusal["error_code"].asString(), "wallet_v3_send_source_unavailable")
            << snapshot_refusal.toStyledString();
        EXPECT_FALSE(snapshot_refusal.isMember("txid"));
    }
    EXPECT_TRUE(f.wallet->get().getPendingPayments().empty());
    ShieldedStateStartupTestAccess::SetRetainedSnapshotBaseForPayment(*f.f.service,0);

    payment["preview"] = true;
    const auto preview = rpc_context_wallet_sendtoaddress(request, payment);
    ASSERT_EQ(preview["status"].asString(), "preview") << preview.toStyledString();
    EXPECT_EQ(preview["change_address"].asString(), f.receive_address);
    EXPECT_GT(preview["available_keys"].asInt(), 0);
    EXPECT_TRUE(f.wallet->get().getPendingPayments().empty());

    payment.removeMember("preview");
    const auto sent = rpc_context_wallet_sendtoaddress(request, payment);
    ASSERT_EQ(sent["status"].asString(), "signed_and_submitted") << sent.toStyledString();
    ASSERT_TRUE(sent["accepted"].asBool()) << sent.toStyledString();
    EXPECT_EQ(sent["change_address"].asString(), f.receive_address);
    ASSERT_EQ(f.wallet->get().getPendingPayments().size(), 1u);
    const auto retained_txid = sent["txid"].asString();
    ASSERT_EQ(retained_txid.size(), 64u);

    // Reopening both wallet and index owners must preserve the same payment
    // reservation. A second attempt may not reuse the funded input.
    f.wallet->Stop();
    f.context.wallet.reset();
    f.wallet.reset();
    f.wallet = std::make_shared<WalletService>();
    f.context.wallet = f.wallet;
    auto reopened = std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(reopened->InitializeFullArchiveV3MetadataOnly());
    auto closed = ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service, std::move(reopened));
    ASSERT_TRUE(closed);
    closed.reset();
    ASSERT_TRUE(f.wallet->Init(f.context));
    ASSERT_TRUE(f.wallet->Start());
    {
        auto use = WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().unlockWallet("canonical-fixture-pass", 0);
        ASSERT_FALSE(use->Wallet().isWalletLocked());
        const auto pending = use->Wallet().getPendingPayments();
        ASSERT_EQ(pending.size(), 1u);
        EXPECT_EQ(pending.front().txid, retained_txid);
    }
    const auto duplicate = rpc_context_wallet_sendtoaddress(request, payment);
    EXPECT_TRUE(duplicate.isMember("error")) << duplicate.toStyledString();
    EXPECT_FALSE(duplicate.isMember("txid"));
    EXPECT_EQ(f.wallet->get().getPendingPayments().size(), 1u);
}

TEST(WalletV3ImportGuard, MandatoryDescriptorRescanRefusesBeforeAnyWalletWrite) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    const auto path=f.f.path/"v3-descriptor-import-index";
    { UTXOIndex v2(path.string());ASSERT_TRUE(v2.Initialize()); }
    (void)UpgradeFullArchiveWalletIndexSchemaToV3(path);
    auto v3=std::make_unique<UTXOIndex>(path.string());
    ASSERT_TRUE(v3->InitializeFullArchiveV3MetadataOnly());
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().setUTXOIndex(nullptr);
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto v3=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
                source,std::move(original));
            (void)v3;
        }
    } restore{*f.f.service,ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(v3))};
    ASSERT_TRUE(f.f.service->HasFullArchiveWalletIndexV3());
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    din::Json params=din::obj();
    params["descriptor"]="tr(0000000000000000000000000000000000000000000000000000000000000001)";
    const auto changes=[&]() {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        return sqlite3_total_changes(lease->Database());
    };
    const auto refuse_without_write=[&](WalletManager::LegacyTransparentState expected) {
        {
            auto use=WalletService::AcquireWalletUse(f.wallet);
            auto lease=use->Wallet().AcquireDatabaseLease();
            EXPECT_EQ(lease->LegacyTransparentState(),expected);
        }
        const int before=changes();
        const auto result=rpc_context_wallet_importtaprootdescriptor(request,params);
        EXPECT_EQ(result["error_code"].asString(),"wallet_v3_descriptor_rescan_unavailable")
            << result.toStyledString();
        EXPECT_FALSE(result.get("success",false).asBool());
        EXPECT_EQ(changes(),before) << "descriptor refusal changed wallet database";
    };
    refuse_without_write(WalletManager::LegacyTransparentState::Absent);
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        auto lease=use->Wallet().AcquireDatabaseLease();
        ASSERT_FALSE(lease->BeginLegacyTransparentMigrationV3(index->Index(),lease->Session()).empty());
    }
    refuse_without_write(WalletManager::LegacyTransparentState::Pending);
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    refuse_without_write(WalletManager::LegacyTransparentState::Complete);
    f.wallet->Stop();
}

// A full archive v3 index is a metadata/receipt handle, not a source of
// unscoped wallet coins. Capture the H102 source with an enrolled named wallet,
// advance the selected tip, and verify that the already checked H102 prefix
// remains independently readable while a fresh capture follows H103.
TEST(WalletV3RecoveryRoute, FullArchiveSourceCapturesNamedWalletAtFixedPrefix) {
    CanonicalRecoveryFixture f(false,true);
    const auto [historical_amount,historical_total]=f.PrepareFundedHistoricalWallet();
    (void)historical_amount;(void)historical_total;
    f.DowngradeToPreIdentityTransparentWallet();
    const auto first_reward=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);

    const auto index_path=f.f.path/"v3-source-capture-index";
    { UTXOIndex v2(index_path.string());ASSERT_TRUE(v2.Initialize()); }
    const auto upgraded=UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    ASSERT_TRUE(std::filesystem::is_regular_file(upgraded.rollback_backup));
    auto metadata=std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(metadata->InitializeFullArchiveV3MetadataOnly());
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().setUTXOIndex(nullptr);
        auto lease=use->Wallet().AcquireDatabaseLease();
        ASSERT_EQ(lease->LegacyTransparentState(),WalletManager::LegacyTransparentState::Absent);
        ASSERT_FALSE(lease->BeginLegacyTransparentMigration().empty());
        ASSERT_EQ(lease->LegacyTransparentState(),WalletManager::LegacyTransparentState::Pending);
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto replacement=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
                source,std::move(original));
            (void)replacement;
        }
    } restore{*f.f.service,ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(metadata))};

    std::shared_ptr<const RuntimeWalletCoverageProjection> h102;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto captured=f.f.service->getRuntimeWalletCoverageV3(
            use->Wallet(),session,index->Index());
        ASSERT_TRUE(captured.ok()) << static_cast<int>(captured.status());
        h102=*captured;
    }
    ASSERT_EQ(h102->TipHeight(),102u);
    ASSERT_EQ(h102->TipHash(),f.f.service->GetActiveTip()->hash);
    const auto address=DecodeWitnessAddress(f.receive_address,"rdin");
    ASSERT_TRUE(address.is_valid);
    size_t historical=0,rewards=0;
    for(const auto& [point,coin]:h102->Coins()) {
        (void)point;
        if(coin.output.scriptPubKey!=address.script_pubkey)continue;
        if(coin.height==101 && !coin.coinbase)++historical;
        if(coin.height==102 && coin.coinbase) {
            EXPECT_EQ(coin.output.value.GetUna(),first_reward);
            ++rewards;
        }
    }
    EXPECT_EQ(historical,1u);
    EXPECT_EQ(rewards,1u);

    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
    ASSERT_EQ(h102->TipHeight(),102u); // owned projection cannot drift with tip
    const auto checked_h102=ShieldedStateStartupTestAccess::ReadDeliveryPrefix(
        *f.f.service,h102->Head());
    ASSERT_TRUE(checked_h102.ok()) << static_cast<int>(checked_h102.status());
    ASSERT_TRUE((*checked_h102)->after_tip);
    EXPECT_EQ((*checked_h102)->after_tip->first,h102->TipHash());
    EXPECT_EQ((*checked_h102)->after_tip->second,102u);
    EXPECT_TRUE((*checked_h102)->events.empty());

    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
    const auto session=use->Wallet().AcquireDatabaseLease()->Session();
    const auto next=f.f.service->getRuntimeWalletCoverageV3(
        use->Wallet(),session,index->Index());
    ASSERT_TRUE(next.ok()) << static_cast<int>(next.status());
    EXPECT_EQ((*next)->TipHeight(),103u);
    EXPECT_EQ((*next)->TipHash(),f.f.service->GetActiveTip()->hash);
    EXPECT_NE((*next)->Head(),h102->Head());
}

TEST(WalletV3RecoveryWorker, MetadataOnlyPassDoesNotOpenLegacyShieldedSidecar) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().create("v3-worker-sidecar-probe");
        use->Wallet().setUTXOIndex(nullptr);
    }
    const auto shielded_path=std::filesystem::path(
        f.wallet->get().GetV7P2MRStorePath()).parent_path()/
        "shielded_notes_v3-worker-sidecar-probe.sqlite";
    ASSERT_FALSE(std::filesystem::exists(shielded_path));
    const auto index_path=f.f.path/"v3-worker-sidecar-index";
    { UTXOIndex v2(index_path.string());ASSERT_TRUE(v2.Initialize()); }
    (void)UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    auto metadata=std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(metadata->InitializeFullArchiveV3MetadataOnly());
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto replacement=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
                source,std::move(original));
            (void)replacement;
        }
    } restore{*f.f.service,ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(metadata))};
    RuntimeDeliveryWorker worker(f.f.service,f.wallet,
        RuntimeDeliveryWorker::Limits{1,std::chrono::minutes(1)});
    worker.Start();
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
    while(worker.Snapshot().slices==0 && std::chrono::steady_clock::now()<deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    worker.Stop();
    ASSERT_GT(worker.Snapshot().slices,0u);
    EXPECT_FALSE(std::filesystem::exists(shielded_path));
}

TEST(WalletV3RecoveryWorker, UnlockStartsOwnerScopedRecoveryWithoutLegacyWriter) {
    CanonicalRecoveryFixture f(true,true);
    const auto [historical_amount,historical_total]=f.PrepareFundedHistoricalWallet();
    (void)historical_amount;
    f.DowngradeToPreIdentityTransparentWallet();
    const auto mined_amount=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);

    const auto index_path=f.f.path/"v3-worker-index";
    { UTXOIndex v2(index_path.string());ASSERT_TRUE(v2.Initialize()); }
    (void)UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    auto metadata=std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(metadata->InitializeFullArchiveV3MetadataOnly());
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().setUTXOIndex(nullptr);
        ASSERT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
            WalletManager::LegacyTransparentState::Absent);
        use->Wallet().lockWallet();
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto replacement=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
                source,std::move(original));
            (void)replacement;
        }
    } restore{*f.f.service,ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(metadata))};

    RuntimeDeliveryWorker worker(f.f.service,f.wallet,
        RuntimeDeliveryWorker::Limits{1,std::chrono::milliseconds(20)});
    const auto wait=[&](const auto& predicate) {
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        for(;;) {
            const auto report=worker.Snapshot();
            if(predicate(report))return report;
            if(std::chrono::steady_clock::now()>=deadline)
                throw std::runtime_error("v3 wallet worker did not reach expected state");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    worker.Start();
    const auto locked=wait([](const auto& report){return report.slices>0;});
    worker.Stop();
    EXPECT_EQ(locked.wallet,RuntimeDeliveryWorker::WalletOutcome::Deferred);
    EXPECT_EQ(locked.wallet_recovery_attempts,0u)
        << "a locked wallet must not start an expensive v3 origin replay";
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(use->Wallet().getBlockchainHeight(),101u);
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
            WalletManager::LegacyTransparentState::Absent);
    }
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    din::Json unlock(Json::arrayValue);unlock.append("canonical-fixture-pass");unlock.append(0);
    const auto response=rpc_context_wallet_unlock(request,unlock);
    ASSERT_TRUE(response["success"].asBool()) << response.toStyledString();
    EXPECT_FALSE(response.isMember("recovery_warning")) << response.toStyledString();
    EXPECT_EQ(response["recovery_mode"].asString(),"owner_scoped_async") << response.toStyledString();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
            WalletManager::LegacyTransparentState::Absent);
    }
    worker.Start();
    const auto unlocked=wait([](const auto& report) {
        return report.slices>0 && report.wallet==RuntimeDeliveryWorker::WalletOutcome::AppliedPrefix;
    });
    worker.Stop();
    ASSERT_TRUE(unlocked.wallet_head);
    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
    const auto session=use->Wallet().AcquireDatabaseLease()->Session();
    const auto indexed=RuntimeIndexDelivery::ReadForWalletV3(
        use->Wallet(),index->Index(),session);
    const auto ordinary=RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session);
    ASSERT_TRUE(indexed);ASSERT_TRUE(ordinary);
    EXPECT_EQ(indexed->cursor,ordinary->cursor);
    EXPECT_EQ(indexed->cursor,*unlocked.wallet_head);
    EXPECT_EQ(indexed->tip_height,102u);
    EXPECT_EQ(use->Wallet().getBlockchainHeight(),102u);
    EXPECT_NEAR(use->Wallet().getBalance().total,
        historical_total+double(mined_amount)/100000000.0,0.00000001);
}

TEST(WalletV3RecoveryWorker, LockedPendingDoesNotReplayUntilUnlock) {
    CanonicalRecoveryFixture f(true,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);

    const auto index_path=f.f.path/"v3-worker-locked-pending-index";
    { UTXOIndex v2(index_path.string());ASSERT_TRUE(v2.Initialize()); }
    (void)UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    auto metadata=std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(metadata->InitializeFullArchiveV3MetadataOnly());
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().setUTXOIndex(nullptr);
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto replacement=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
                source,std::move(original));
            (void)replacement;
        }
    } restore{*f.f.service,ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(metadata))};
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        auto lease=use->Wallet().AcquireDatabaseLease();
        ASSERT_FALSE(lease->BeginLegacyTransparentMigrationV3(index->Index(),lease->Session()).empty());
    }
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().lockWallet();
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
            WalletManager::LegacyTransparentState::Pending);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto direct=f.f.service->resumeRuntimeWalletRecoveryV3IfNeeded(
            use->Wallet(),index->Index(),session);
        EXPECT_EQ(direct.status(),Status::Invalid)
            << "direct startup recovery must defer before origin replay while locked";
    }

    RuntimeDeliveryWorker worker(f.f.service,f.wallet,
        RuntimeDeliveryWorker::Limits{1,std::chrono::milliseconds(20)});
    worker.Start();
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
    while(worker.Snapshot().slices<3 && std::chrono::steady_clock::now()<deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    worker.Stop();
    const auto locked=worker.Snapshot();
    ASSERT_GE(locked.slices,3u);
    EXPECT_EQ(locked.wallet,RuntimeDeliveryWorker::WalletOutcome::Deferred);
    EXPECT_EQ(locked.wallet_recovery_attempts,0u)
        << "a locked pending wallet must not repeat full v3 origin replay";
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
            WalletManager::LegacyTransparentState::Pending);
        use->Wallet().unlockWallet("canonical-fixture-pass",0);
    }
    worker.Start();
    const auto ready_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
    while(worker.Snapshot().wallet!=RuntimeDeliveryWorker::WalletOutcome::AppliedPrefix &&
          std::chrono::steady_clock::now()<ready_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    worker.Stop();
    EXPECT_EQ(worker.Snapshot().wallet,RuntimeDeliveryWorker::WalletOutcome::AppliedPrefix);
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
        WalletManager::LegacyTransparentState::Complete);
}

// Issue #939: a wallet a full-archive v3 node has not enrolled yet, while
// locked, was reported as a retryable "catching up". It can only proceed after
// an unlock, so every balance view must say exactly that.
TEST(WalletV3RecoveryRoute, LockedUnenrolledWalletReportsUnlockRequired) {
    CanonicalRecoveryFixture f(true,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    const auto index_path=f.f.path/"v3-unlock-required-index";
    { UTXOIndex v2(index_path.string());ASSERT_TRUE(v2.Initialize()); }
    (void)UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    auto metadata=std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(metadata->InitializeFullArchiveV3MetadataOnly());
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().setUTXOIndex(nullptr);
        use->Wallet().DisableLegacyRescansForFullArchiveV3();
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto replacement=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
                source,std::move(original));
            (void)replacement;
        }
    } restore{*f.f.service,ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(metadata))};
    ExecutionContext request;
    request.daemon=&f.context;
    request.walletName="canonical-recovery";
    const auto expect_unlock_required=[&](const char* phase) {
        const auto balance=rpc_context_wallet_getbalance(request,din::obj());
        EXPECT_EQ(balance["error_code"].asString(),"wallet_unlock_required")
            << phase << "\n" << balance.toStyledString();
        EXPECT_EQ(balance["error"].asString(),WalletManager::kWalletUnlockRequiredForV3Enrollment);
        EXPECT_FALSE(balance["retryable"].asBool()) << phase;
        const auto info=rpc_context_wallet_getwalletinfo(request,din::obj());
        EXPECT_EQ(info["error_code"].asString(),"wallet_unlock_required")
            << phase << "\n" << info.toStyledString();
        EXPECT_EQ(info["balance_status"].asString(),"unlock_required") << phase;
    };
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().lockWallet();
        ASSERT_TRUE(use->Wallet().isWalletLocked());
        ASSERT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
            WalletManager::LegacyTransparentState::Absent);
    }
    expect_unlock_required("absent");
    {
        // Enrollment begins only with the seed; re-lock once it is Pending.
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().unlockWallet("canonical-fixture-pass",0);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        {
            auto lease=use->Wallet().AcquireDatabaseLease();
            ASSERT_FALSE(lease->BeginLegacyTransparentMigrationV3(index->Index(),lease->Session()).empty());
        }
        use->Wallet().lockWallet();
        ASSERT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
            WalletManager::LegacyTransparentState::Pending);
    }
    expect_unlock_required("pending");
    // Once unlocked, the remaining wait is real enrollment work: the ordinary
    // retryable "catching up" state, not an unlock request.
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().unlockWallet("canonical-fixture-pass",0);
    }
    const auto unlocked=rpc_context_wallet_getbalance(request,din::obj());
    EXPECT_EQ(unlocked["error_code"].asString(),"wallet_balance_not_current") << unlocked.toStyledString();
    EXPECT_TRUE(unlocked["retryable"].asBool());
}

// A complete legacy wallet, just unlocked on a node at the tip, whose delivery
// has written its durable heights but not yet published the in-memory one.
// Every balance route must report the agreed retryable catch-up, not a bare
// "height publication pending" that the app shows as an error.
TEST(WalletV3RecoveryRoute, HeightPublicationPendingReportsCatchingUp) {
    CanonicalRecoveryFixture f(true,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    const auto index_path=f.f.path/"v3-height-publication-index";
    { UTXOIndex v2(index_path.string());ASSERT_TRUE(v2.Initialize()); }
    (void)UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    auto metadata=std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(metadata->InitializeFullArchiveV3MetadataOnly());
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().setUTXOIndex(nullptr);
        use->Wallet().DisableLegacyRescansForFullArchiveV3();
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto replacement=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
                source,std::move(original));
            (void)replacement;
        }
    } restore{*f.f.service,ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(metadata))};
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().lockWallet();
        use->Wallet().unlockWallet("canonical-fixture-pass",0);
    }
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ExecutionContext request;
    request.daemon=&f.context;
    request.walletName="canonical-recovery";
    const auto ready=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(ready.isMember("error")) << ready.toStyledString();

    {
        // Durable heights one ahead of the published in-memory height.
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        ASSERT_EQ(sqlite3_exec(lease->Database(),
            "UPDATE tip SET height=height+1 WHERE rowid=1;"
            "UPDATE sync_meta SET last_scanned_height=last_scanned_height+1 WHERE id=1",
            nullptr,nullptr,nullptr),SQLITE_OK);
    }
    {
        // Other callers keep the exact text.
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        try {
            lease->RequireLegacyTransparentFinancialReady();
            ADD_FAILURE() << "the publication window must refuse";
        } catch (const WalletManager::HeightPublicationPending& e) {
            EXPECT_STREQ(e.what(),"Legacy transparent wallet height publication pending");
        }
    }
    const auto expect_catching_up=[&](const char* method,const din::Json& reply) {
        EXPECT_EQ(reply["error"].asString(),
            "Legacy transparent wallet is catching up to the selected chain")
            << method << "\n" << reply.toStyledString();
        EXPECT_EQ(reply["error_code"].asString(),"wallet_balance_not_current") << method;
        EXPECT_TRUE(reply["retryable"].asBool()) << method;
    };
    expect_catching_up("wallet.getbalance",rpc_context_wallet_getbalance(request,din::obj()));
    expect_catching_up("wallet.listunspent",rpc_context_wallet_listunspent(request,din::obj()));
    expect_catching_up("wallet.listtransactions",
        rpc_context_wallet_listtransactions(request,din::obj()));
    // No "current again" step here: the direct edit above trips the
    // ordinary-delivery guard, which then needs a baseline reconcile.
}

namespace {
// Installs a full-archive v3 metadata index for the enclosing scope and puts
// the active wallet in the v3 configuration the daemon uses.
struct NativeV3IndexScope {
    ChainstateService& source;
    std::filesystem::path path;
    std::unique_ptr<UTXOIndex> original;
    NativeV3IndexScope(CanonicalRecoveryFixture& f,const char* name):source(*f.f.service),path(f.f.path/name) {
        { UTXOIndex v2(path.string());OrchardAdmissionFixture::Require(v2.Initialize()); }
        (void)UpgradeFullArchiveWalletIndexSchemaToV3(path);
        auto metadata=std::make_unique<UTXOIndex>(path.string());
        OrchardAdmissionFixture::Require(metadata->InitializeFullArchiveV3MetadataOnly());
        {
            auto use=WalletService::AcquireWalletUse(f.wallet);
            use->Wallet().setUTXOIndex(nullptr);
            use->Wallet().DisableLegacyRescansForFullArchiveV3();
        }
        original=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(source,std::move(metadata));
    }
    ~NativeV3IndexScope() {
        auto replacement=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(source,std::move(original));
        (void)replacement;
    }
};
int NativeTestCount(WalletManager& wallet,const std::string& sql) {
    auto lease=wallet.AcquireDatabaseLease();sqlite3_stmt* q=nullptr;
    OrchardAdmissionFixture::Require(sqlite3_prepare_v2(lease->Database(),sql.c_str(),-1,&q,nullptr)==SQLITE_OK);
    OrchardAdmissionFixture::Require(sqlite3_step(q)==SQLITE_ROW);
    const int value=sqlite3_column_int(q,0);sqlite3_finalize(q);return value;
}
std::string NativePoolAddress(WalletManager& wallet,int index) {
    auto lease=wallet.AcquireDatabaseLease();sqlite3_stmt* q=nullptr;
    OrchardAdmissionFixture::Require(sqlite3_prepare_v2(lease->Database(),
        "SELECT address FROM addresses WHERE account=0 AND change=0 AND idx=?",-1,&q,nullptr)==SQLITE_OK);
    sqlite3_bind_int(q,1,index);
    OrchardAdmissionFixture::Require(sqlite3_step(q)==SQLITE_ROW);
    std::string address(reinterpret_cast<const char*>(sqlite3_column_text(q,0)));
    sqlite3_finalize(q);return address;
}
bool HasNativeStateColumn(WalletManager& wallet) {
    return NativeTestCount(wallet,
        "SELECT count(*) FROM pragma_table_info('wallet_meta') WHERE name='runtime_native_v3_state_v1'")==1;
}
} // namespace

// Issue #939 phase 1 (replaces the interim "unsupported" contract): a native
// wallet (Orchard owner, created or restored by 8.2.x) is now enrollable on a
// v3 node. Until it is native-complete its reads refuse honestly: "unlock
// required" while locked (enrollment needs the seed), the retryable catch-up
// once unlocked. Pending also refuses new addresses.
TEST(WalletV3NativeInterim, UnenrolledNativeWalletReportsUnlockRequiredThenCatchesUp) {
    CanonicalRecoveryFixture f(true,false);   // create(): native, Orchard owner
    const auto first=f.MineToWallet();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        ASSERT_TRUE(lease->HasOrchardOwnerState());
        ASSERT_EQ(lease->LegacyTransparentState(),WalletManager::LegacyTransparentState::Absent);
    }
    NativeV3IndexScope v3(f,"v3-native-interim-index");
    ExecutionContext request;
    request.daemon=&f.context;
    request.walletName="canonical-recovery";
    const auto expect_unlock_required=[&](const char* phase) {
        const auto balance=rpc_context_wallet_getbalance(request,din::obj());
        EXPECT_EQ(balance["error_code"].asString(),"wallet_unlock_required")
            << phase << "\n" << balance.toStyledString();
        EXPECT_EQ(balance["error"].asString(),WalletManager::kWalletUnlockRequiredForV3Enrollment);
        EXPECT_FALSE(balance["retryable"].asBool()) << phase;
        const auto info=rpc_context_wallet_getwalletinfo(request,din::obj());
        EXPECT_EQ(info["balance_status"].asString(),"unlock_required") << phase;
    };
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().lockWallet();
    }
    expect_unlock_required("absent");
    std::string error;
    EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::Deferred) << "a locked native wallet cannot enroll";
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->NativeV3TransparentState(),
            WalletManager::NativeV3State::Absent);
        use->Wallet().unlockWallet("canonical-fixture-pass",0);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        {
            auto lease=use->Wallet().AcquireDatabaseLease();
            ASSERT_FALSE(lease->BeginNativeTransparentMigrationV3(index->Index(),lease->Session()).empty());
        }
        use->Wallet().lockWallet();
    }
    expect_unlock_required("pending");
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().unlockWallet("canonical-fixture-pass",0);
    }
    const auto unlocked=rpc_context_wallet_getbalance(request,din::obj());
    EXPECT_EQ(unlocked["error_code"].asString(),"wallet_balance_not_current") << unlocked.toStyledString();
    EXPECT_TRUE(unlocked["retryable"].asBool());
    const auto address=rpc_context_wallet_getnewaddress(request,din::obj());
    EXPECT_EQ(address["error_code"].asString(),"wallet_native_address_unavailable_on_v3")
        << address.toStyledString();
    EXPECT_FALSE(address.isMember("address"));
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    const auto complete=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(complete.isMember("error")) << complete.toStyledString();
    EXPECT_NEAR(complete["total"].asDouble(),double(first)/1e8,1e-8);
}

// Issue #939 phase 1: an Orchard-owner wallet the native route cannot serve
// (here: no Orchard account catalog to authenticate) keeps the interim honest
// refusal, accepts no new address, and is never enrolled in either class.
TEST(WalletV3NativeInterim, UnservableNativeWalletKeepsUnsupportedRefusal) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        ASSERT_EQ(sqlite3_exec(use->Wallet().getCurrentDatabase(),
            "DELETE FROM settings WHERE key='orchard_account_catalog_v1'",nullptr,nullptr,nullptr),SQLITE_OK);
        auto lease=use->Wallet().AcquireDatabaseLease();
        ASSERT_TRUE(lease->HasOrchardOwnerState());
        ASSERT_FALSE(lease->NativeV3Enrollable());
    }
    NativeV3IndexScope v3(f,"v3-native-unservable-index");
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    const auto balance=rpc_context_wallet_getbalance(request,din::obj());
    EXPECT_EQ(balance["error_code"].asString(),"wallet_native_unsupported_on_v3") << balance.toStyledString();
    EXPECT_FALSE(balance["retryable"].asBool());
    const auto address=rpc_context_wallet_getnewaddress(request,din::obj());
    EXPECT_EQ(address["error_code"].asString(),"wallet_native_unsupported_on_v3") << address.toStyledString();
    std::string error;
    EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),WalletService::CanonicalRecovery::Deferred);
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_FALSE(HasNativeStateColumn(use->Wallet()));
    EXPECT_FALSE(HasLegacyStateColumn(use->Wallet()));
}

// Issue #939 phase 1: a v3 node creates wallets it can serve. A freshly
// generated identity has no history the native route cannot see, so creation
// is allowed and its sealed birth enrolls it without a genesis replay. A
// restored seed may own Orchard history that v3 cannot deliver before phase
// 3, so restoring stays refused.
// v8.2.4: restores are served on v3 too (WalletV3NativeRestore); this case
// keeps the generated-wallet creation contract.
// Mainnet, 2026-11-23/24: a Windows desktop whose data had been started from
// a snapshot at 52,287 (since backfilled and fully validated) let the user
// create a wallet on 8.2.5 and mine 1,100 DIN to it. The wallet showed zero:
// that node's wallet index can never be upgraded to v3, and a native wallet is
// not served through the legacy index of an older-snapshot node. Creation is
// refused there, before anything is written, with the way out. A plain
// full-archive node with a legacy index keeps creating wallets as before.
TEST(WalletV3NativeInterim, OlderSnapshotNodeRefusesToCreateAWalletItCouldNeverCredit) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    ExecutionContext request;
    request.daemon=&f.context;
    registerV7PqWalletMethods();
    std::string why;
    ASSERT_TRUE(f.f.service->NativeWalletServable(&why))<<why;   // plain full archive, legacy index
    const auto wallets_before=[&]{auto use=WalletService::AcquireWalletUse(f.wallet);return use->Wallet().exists("older-snapshot");}();
    ASSERT_FALSE(wallets_before);
    {
        // The marker an older snapshot leaves in the wallet index.
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        index->Index().ApplyAtomically([&]{
            if(!index->Index().SetMetadata("wallet_snapshot_recovery_base_height","52287"))
                throw std::runtime_error("fixture recovery base");
        });
    }
    EXPECT_FALSE(f.f.service->NativeWalletServable(&why));
    EXPECT_NE(why.find("older snapshot"),std::string::npos)<<why;
    din::Json create(Json::arrayValue);create.append("older-snapshot");
    const auto refused=rpc_context_wallet_createhd(request,create);
    ASSERT_TRUE(refused.isMember("error"))<<refused.toStyledString();
    EXPECT_EQ(refused["error_code"].asString(),"native_wallet_unservable");
    EXPECT_FALSE(refused["retryable"].asBool());
    EXPECT_FALSE(refused.isMember("mnemonic"));   // nothing was generated or shown
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_FALSE(use->Wallet().exists("older-snapshot"));
    }
    {
        // Without the marker the same node creates the wallet, as before.
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        index->Index().ApplyAtomically([&]{
            if(!index->Index().DeleteMetadata("wallet_snapshot_recovery_base_height"))
                throw std::runtime_error("fixture recovery base removal");
        });
    }
    ASSERT_TRUE(f.f.service->NativeWalletServable(&why))<<why;
    din::Json again(Json::arrayValue);again.append("plain-archive");
    const auto created=rpc_context_wallet_createhd(request,again);
    EXPECT_FALSE(created.isMember("error"))<<created.toStyledString();
    EXPECT_TRUE(created.isMember("mnemonic"));
}
// What a real 52,287-snapshot desktop's wallet index holds once it is fully
// validated and backfilled (read from a copy, 2026-11-24): the lifecycle base,
// no wallet recovery base. That alone refuses, with no pre-base coin set in
// the chain database, so the refusal does not hang on a single marker.
TEST(WalletV3NativeInterim, TheSnapshotLifecycleBaseAloneRefusesWalletCreation) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    ExecutionContext request;
    request.daemon=&f.context;
    registerV7PqWalletMethods();
    std::string why;
    // Servable before the marker: so no pre-base coin set and no other marker is present.
    ASSERT_TRUE(f.f.service->NativeWalletServable(&why))<<why;
    {
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        index->Index().ApplyAtomically([&]{
            if(!index->Index().SetMetadata("assumeutxo_lifecycle_state","fully_validated")||
               !index->Index().SetMetadata("assumeutxo_lc_base_height","52287"))
                throw std::runtime_error("fixture lifecycle base");
        });
    }
    EXPECT_FALSE(f.f.service->NativeWalletServable(&why));
    din::Json create(Json::arrayValue);create.append("lifecycle-base");
    const auto refused=rpc_context_wallet_createhd(request,create);
    EXPECT_EQ(refused["error_code"].asString(),"native_wallet_unservable")<<refused.toStyledString();
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_FALSE(use->Wallet().exists("lifecycle-base"));
}
// The same node with no wallet at all must not be handed an implicit
// "default" wallet at start: nothing would ever tell the user it cannot be
// credited. WalletService::Start acts only on this decision.
TEST(WalletV3NativeInterim, NoImplicitDefaultWalletOnANodeThatCouldNeverCreditIt) {
    using W=WalletService::ImplicitDefaultWallet;
    EXPECT_EQ(WalletService::DecideImplicitDefaultWallet(false,false,false,false),W::NoneNeverCredited);
    EXPECT_EQ(WalletService::DecideImplicitDefaultWallet(false,false,true,false),W::Create);      // plain archive: as before
    EXPECT_EQ(WalletService::DecideImplicitDefaultWallet(true,false,true,false),W::NoneOnV3Index);
    EXPECT_EQ(WalletService::DecideImplicitDefaultWallet(false,true,true,true),W::NoneWhileSnapshotLoads);
    // A snapshot still loading says "wait", not "never": it may become servable.
    EXPECT_EQ(WalletService::DecideImplicitDefaultWallet(false,true,false,true),W::NoneWhileSnapshotLoads);
    // It would take the only place of a node started from a snapshot.
    EXPECT_EQ(WalletService::DecideImplicitDefaultWallet(false,false,true,true),W::NoneOnSnapshotNode);
}
// A node synced from the first block (v3 index) is where a new wallet belongs.
TEST(WalletV3NativeInterim, V3CreatesGeneratedWalletsWithThreeAddresses) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-create-index");
    ExecutionContext request;
    request.daemon=&f.context;
    registerV7PqWalletMethods();
    din::Json create(Json::arrayValue);create.append("native-rpc");
    const auto created=rpc_context_wallet_createhd(request,create);
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    EXPECT_TRUE(created.isMember("mnemonic"));
    ASSERT_TRUE(created.isMember("first_address")) << created.toStyledString();
    ASSERT_TRUE(created.isMember("first_p2mr_address")) << created.toStyledString();
    EXPECT_TRUE(created["first_p2mr_address"].asString().starts_with("rdin1r"));
    ASSERT_TRUE(created.isMember("first_orchard_address")) << created.toStyledString();
    EXPECT_TRUE(created["addresses_ready"].asBool()) << created.toStyledString();
    EXPECT_FALSE(created.isMember("orchard_deferred")) << created.toStyledString();
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        request.walletName="native-rpc";
        const auto ready=rpc_context_wallet_getbalance(request,din::obj());
        EXPECT_EQ(ready["send_scope"].asString(),"transparent_native_v3") << ready.toStyledString();
        EXPECT_TRUE(ready["send_ready"].asBool()) << ready.toStyledString();
    }
    // The account created with the wallet is delivered by the v3 worker.
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_EQ(use->Wallet().getCurrentWalletName(),"native-rpc");
    {
        auto lease=use->Wallet().AcquireDatabaseLease();
        EXPECT_EQ(lease->NativeV3TransparentState(),WalletManager::NativeV3State::Complete);
        EXPECT_TRUE(lease->SealedFreshBirthHeight(lease->Session()).has_value());
    }
    {
        // The creation-time Orchard account 0 was delivered to the authenticated
        // head by the v3 Orchard step.
        const auto view=f.f.service->getRuntimeAccountReplay();
        ASSERT_TRUE(view.ok());
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto account=wallet::OrchardAccountDelivery::ReadForReplay(use->Wallet(),session,
            {(*view)->Profile().domain,(*view)->Profile().activation_height,0},**view);
        EXPECT_EQ(account.account.Delivery().sequence,(*view)->Head().sequence);
        EXPECT_EQ(account.account.Delivery().digest,(*view)->Head().digest);
    }
    // The creation-time Taproot receiver (index 0) and the pool are enrolled.
    EXPECT_EQ(NativeTestCount(use->Wallet(),"SELECT count(*) FROM addresses WHERE account=0 AND change=0"),
        WalletManager::kNativeV3ReceivePool);
}

TEST(WalletV3NativeInterim, WizardCreatesTwentyIssuedTaprootAndOneIssuedP2MR) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-wizard-addresses-index");
    registerV7PqWalletMethods();
    ExecutionContext request;request.daemon=&f.context;
    auto create=din::obj();
    create["name"]="native-wizard-addresses";
    create["initial_taproot_addresses"]=20;
    const auto created=rpc_context_wallet_createhd(request,create);
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    ASSERT_TRUE(created["taproot_receive_addresses"].isArray());
    ASSERT_EQ(created["taproot_receive_addresses"].size(),20u);
    EXPECT_EQ(created["taproot_receive_addresses"][0].asString(),
              created["first_address"].asString());
    std::set<std::string> distinct;
    for (const auto& address:created["taproot_receive_addresses"])
        distinct.insert(address.asString());
    EXPECT_EQ(distinct.size(),20u);
    EXPECT_TRUE(created.isMember("first_p2mr_address"));
    EXPECT_TRUE(created.isMember("first_orchard_address"));
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
              WalletService::CanonicalRecovery::AppliedPrefix) << error;
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_EQ(NativeTestCount(use->Wallet(),
        "SELECT count(*) FROM native_v3_address_pool WHERE chain=0 AND issued=1"),20);
    EXPECT_EQ(NativeTestCount(use->Wallet(),
        "SELECT count(*) FROM native_v3_p2mr_pool WHERE issued=1"),1);
    request.walletName="native-wizard-addresses";
    const auto listed=rpc_context_wallet_listaddresses(request,din::obj());
    ASSERT_TRUE(listed.isArray()) << listed.toStyledString();
    int taproot=0,p2mr=0;
    for(const auto& row:listed) {
        if(row["type"].asString()=="p2tr") ++taproot;
        if(row["type"].asString()=="p2mr") ++p2mr;
    }
    EXPECT_EQ(taproot,20);
    EXPECT_EQ(p2mr,1);
}

TEST(WalletV3NativeInterim, MobileCreationNamesFromFirstAddressAndSealsBirth) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-mobile-generated-birth-index");
    registerV7PqWalletMethods();
    ExecutionContext request;request.daemon=&f.context;
    auto create=din::obj();
    create["name_from_first_address"]=true;
    create["word_count"]=12;
    const auto created=rpc_context_wallet_createhd(request,create);
    ASSERT_FALSE(created.isMember("error"))<<created.toStyledString();
    const auto address=created["first_address"].asString();
    std::array<unsigned char,SHA256_DIGEST_LENGTH> digest{};
    SHA256(reinterpret_cast<const unsigned char*>(address.data()),address.size(),digest.data());
    static constexpr char hex[]="0123456789abcdef";
    std::string expected="dinerodpi-";
    for(size_t i=0;i<8;++i) {expected.push_back(hex[digest[i]>>4]);expected.push_back(hex[digest[i]&15]);}
    EXPECT_EQ(created["wallet_name"].asString(),expected);
    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto lease=use->Wallet().AcquireDatabaseLease();
    EXPECT_EQ(lease->WalletName(),expected);
    EXPECT_TRUE(lease->SealedFreshBirthHeight(lease->Session()).has_value());
}

TEST(WalletV3NativeInterim, EncryptedV3CreationIssuesThreeAddressesAndRelocks) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-encrypted-create-index");
    registerV7PqWalletMethods();
    ExecutionContext request;request.daemon=&f.context;
    din::Json create(Json::arrayValue);
    create.append("native-encrypted");create.append(12);create.append("");
    create.append("fixture-create-password");
    const auto created=rpc_context_wallet_createhd(request,create);
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    EXPECT_TRUE(created["encrypted"].asBool());
    ASSERT_TRUE(created["addresses_ready"].asBool()) << created.toStyledString();
    EXPECT_TRUE(created.isMember("first_address"));
    EXPECT_TRUE(created.isMember("first_p2mr_address"));
    EXPECT_TRUE(created["first_p2mr_address"].asString().starts_with("rdin1r"));
    EXPECT_TRUE(created.isMember("first_orchard_address"));
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_TRUE(use->Wallet().isWalletLocked());
    use->Wallet().unlockWallet("fixture-create-password",0);
    request.walletName="native-encrypted";
    const auto* list=g_rpcRegistry.lookup("wallet.listp2mraddresses");
    ASSERT_NE(list,nullptr);
    const auto addresses=(*list)(request,din::obj());
    ASSERT_TRUE(addresses["addresses"].isArray()) << addresses.toStyledString();
    ASSERT_EQ(addresses["addresses"].size(),1u) << addresses.toStyledString();
    EXPECT_EQ(addresses["addresses"][0]["address"].asString(),
              created["first_p2mr_address"].asString());
}

TEST(WalletV3NativeInterim, WizardEncryptionAfterThreeAddressCreationKeepsP2MR) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-wizard-encryption-index");
    registerV7PqWalletMethods();
    ExecutionContext request;request.daemon=&f.context;
    din::Json create(Json::arrayValue);create.append("native-wizard");
    const auto created=rpc_context_wallet_createhd(request,create);
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    ASSERT_TRUE(created["addresses_ready"].asBool()) << created.toStyledString();
    auto use=WalletService::AcquireWalletUse(f.wallet);
    use->Wallet().encryptWallet("fixture-wizard-password");
    ASSERT_TRUE(use->Wallet().isWalletLocked());
    use->Wallet().unlockWallet("fixture-wizard-password",0);
    request.walletName="native-wizard";
    const auto* list=g_rpcRegistry.lookup("wallet.listp2mraddresses");
    ASSERT_NE(list,nullptr);
    const auto addresses=(*list)(request,din::obj());
    ASSERT_TRUE(addresses["addresses"].isArray()) << addresses.toStyledString();
    ASSERT_EQ(addresses["addresses"].size(),1u);
    EXPECT_EQ(addresses["addresses"][0]["address"].asString(),
              created["first_p2mr_address"].asString());
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    const auto ready=rpc_context_wallet_getbalance(request,din::obj());
    EXPECT_TRUE(ready["send_ready"].asBool()) << ready.toStyledString();
}

TEST(WalletV3NativeInterim, GeneratedThreeLaneWalletCanSendWithOrchardAccount) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-three-lane-send-index");
    registerV7PqWalletMethods();
    ExecutionContext request;request.daemon=&f.context;
    din::Json create(Json::arrayValue);create.append("native-three-lane");
    const auto created=rpc_context_wallet_createhd(request,create);
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    ASSERT_TRUE(created["addresses_ready"].asBool()) << created.toStyledString();
    request.walletName="native-three-lane";
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    // Fund the new PQ lane itself. A creation-time address must be watched,
    // recovered and spendable, not merely present in the RPC response.
    f.receive_address=created["first_p2mr_address"].asString();
    (void)f.MineToWallet();
    // Wallet availability deliberately uses the stricter 100-confirmation
    // policy even on regtest. Advance through that wallet threshold.
    for(int i=0;i<100;++i)f.MineEmpty();
    din::Json ready;
    for(int pass=0;pass<128;++pass) {
        const auto progress=f.wallet->RecoverActiveWalletFromCanonicalSource(&error);
        ASSERT_NE(progress,WalletService::CanonicalRecovery::Deferred) << error;
        ready=rpc_context_wallet_getbalance(request,din::obj());
        if(!ready.isMember("error"))break;
        ASSERT_EQ(ready["error_code"].asString(),"wallet_balance_not_current")
            << ready.toStyledString();
    }
    ASSERT_FALSE(ready.isMember("error")) << ready.toStyledString();
    ASSERT_TRUE(ready["send_ready"].asBool()) << ready.toStyledString();
    ASSERT_GT(ready["spendable"].asDouble(),0.0);
    din::Json payment=din::obj();
    payment["address"]=OrchardMiningPayout;
    payment["amount_una"]=Json::UInt64(100000);payment["fee_rate"]=1;
    const auto sent=rpc_context_wallet_sendtoaddress(request,payment);
    EXPECT_EQ(sent["status"].asString(),"signed_and_submitted") << sent.toStyledString();
    EXPECT_TRUE(sent["accepted"].asBool()) << sent.toStyledString();
    EXPECT_EQ(f.wallet->get().getPendingPayments().size(),1u);
}

// Issue #939: a freshly GENERATED wallet carries a sealed birth height; a
// restored one never does, and a tampered record fails closed.
TEST(WalletFreshBirth, SealedOnlyForGeneratedIdentityAndAuthenticated) {
    CanonicalRecoveryFixture f(false,false);
    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto& wallet=use->Wallet();
    wallet.createFromGeneratedBip39("fresh-birth",WalletManager::GenerateBip39Identity(12,""),"",155669u);
    {
        auto lease=wallet.AcquireDatabaseLease();
        EXPECT_EQ(lease->SealedFreshBirthHeight(lease->Session()),std::optional<uint32_t>(155669u));
    }
    // Importing different recovery words into an existing generated wallet
    // must not turn its birth certificate into proof for the imported seed.
    std::vector<uint8_t> other_seed;
    ASSERT_TRUE(bip39::MnemonicToSeed(
        "abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon about",
        "",other_seed));
    ASSERT_FALSE(wallet.storeMasterSeed(other_seed,"",true));
    {
        auto lease=wallet.AcquireDatabaseLease();
        EXPECT_EQ(lease->SealedFreshOrdinaryBirthHeight(lease->Session()),
            std::optional<uint32_t>(155669u));
    }
    // Tamper: any change to the sealed value must refuse, never pass as fresh.
    // Always CHANGE the last byte (a fixed '00' would be a no-op ~1/256 times,
    // leaving a valid record that is correctly accepted).
    auto* db=wallet.getCurrentDatabase();
    const auto sealed_value=[&] {
        sqlite3_stmt* q=nullptr;std::string v;
        if(sqlite3_prepare_v2(db,"SELECT value FROM settings WHERE key='wallet_fresh_birth_v1'",-1,&q,nullptr)==SQLITE_OK &&
           sqlite3_step(q)==SQLITE_ROW)
            v.assign(reinterpret_cast<const char*>(sqlite3_column_text(q,0)),sqlite3_column_bytes(q,0));
        sqlite3_finalize(q);return v;
    };
    const auto before_tamper=sealed_value();
    ASSERT_FALSE(before_tamper.empty());
    ASSERT_EQ(sqlite3_exec(db,"UPDATE settings SET value=substr(value,1,length(value)-2)||"
        "CASE WHEN substr(value,-2)='00' THEN '01' ELSE '00' END "
        "WHERE key='wallet_fresh_birth_v1'",nullptr,nullptr,nullptr),SQLITE_OK);
    ASSERT_EQ(sqlite3_changes(db),1);
    ASSERT_NE(sealed_value(),before_tamper) << "tamper must change the sealed record";
    {
        auto lease=wallet.AcquireDatabaseLease();
        EXPECT_THROW((void)lease->SealedFreshBirthHeight(lease->Session()),std::exception);
    }
    // Locked: the record cannot be read without the seed.
    wallet.createFromGeneratedBip39("fresh-birth-locked",WalletManager::GenerateBip39Identity(12,""),"",155669u);
    wallet.encryptWallet("fresh-birth-pass");
    if(!wallet.isWalletLocked())wallet.lockWallet();
    {
        auto lease=wallet.AcquireDatabaseLease();
        EXPECT_THROW((void)lease->SealedFreshBirthHeight(lease->Session()),std::exception);
    }
    wallet.unlockWallet("fresh-birth-pass",0);
    {
        auto lease=wallet.AcquireDatabaseLease();
        EXPECT_EQ(lease->SealedFreshBirthHeight(lease->Session()),std::optional<uint32_t>(155669u));
    }
    // A restore never carries the record.
    wallet.createFromBip39("restored-birth",
        "abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon about","");
    {
        auto lease=wallet.AcquireDatabaseLease();
        EXPECT_EQ(lease->SealedFreshBirthHeight(lease->Session()),std::nullopt);
    }
}

namespace {
WalletService::CanonicalRecovery RecoverActiveOnV3WithoutPreactivationBody(
    CanonicalRecoveryFixture& f,const char* index_name,std::string& error);
}

TEST(WalletFreshBirth, OrdinaryShortcutRejectsOutsideScriptsButKeepsGeneratedP2MR) {
    CanonicalRecoveryFixture f(false,false);
    const auto birth=Params().orchard_activation_height;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().createFromGeneratedBip39("fresh-import-guard",
            WalletManager::GenerateBip39Identity(12,""),"",birth);
        ASSERT_FALSE(use->Wallet().getNewAddress().empty());
        auto lease=use->Wallet().AcquireDatabaseLease();
        EXPECT_EQ(lease->SealedFreshOrdinaryBirthHeight(lease->Session()),
            std::optional<uint32_t>(birth));
    }
    registerV7PqWalletMethods();
    ExecutionContext request;request.daemon=&f.context;request.walletName="fresh-import-guard";
    const auto* generated=g_rpcRegistry.lookup("wallet.getnewp2mraddress");
    const auto* imported=g_rpcRegistry.lookup("wallet.importp2mrseed");
    ASSERT_NE(generated,nullptr);ASSERT_NE(imported,nullptr);
    din::Json p=din::obj();p["hrp"]="rdin";
    const auto created=(*generated)(request,p);
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        EXPECT_EQ(lease->SealedFreshOrdinaryBirthHeight(lease->Session()),
            std::optional<uint32_t>(birth));
    }
    // An imported PQ seed can assert an ordinary-looking derivation path.
    // Only rederivation from this wallet's BIP39 seed may retain the shortcut.
    din::Json outside=din::obj();outside["seed_hex"]=std::string(64,'7');
    outside["derivation_path"]="m/88'/1448'/0'/0/61";outside["hrp"]="rdin";
    const auto import_result=(*imported)(request,outside);
    ASSERT_FALSE(import_result.isMember("error")) << import_result.toStyledString();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        EXPECT_EQ(lease->SealedFreshBirthHeight(lease->Session()),
            std::optional<uint32_t>(birth));
        EXPECT_EQ(lease->SealedFreshOrdinaryBirthHeight(lease->Session()),std::nullopt);
    }
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().createFromGeneratedBip39("fresh-watch-guard",
            WalletManager::GenerateBip39Identity(12,""),"",birth);
        ASSERT_FALSE(use->Wallet().getNewAddress().empty());
        auto* db=use->Wallet().getCurrentDatabase();
        ASSERT_EQ(sqlite3_exec(db,"INSERT INTO watch_scripts(script_pubkey,path,is_change,last_seen_height,created_at) "
            "VALUES(X'51200101010101010101010101010101010101010101010101010101010101010101',"
            "'external:watch',0,0,0)",nullptr,nullptr,nullptr),SQLITE_OK);
        auto lease=use->Wallet().AcquireDatabaseLease();
        EXPECT_EQ(lease->SealedFreshOrdinaryBirthHeight(lease->Session()),std::nullopt);
    }
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().createFromGeneratedBip39("fresh-descriptor-guard",
            WalletManager::GenerateBip39Identity(12,""),"",birth);
        ASSERT_FALSE(use->Wallet().getNewAddress().empty());
        auto* db=use->Wallet().getCurrentDatabase();
        ASSERT_EQ(sqlite3_exec(db,"INSERT INTO imported_descriptors(descriptor,descriptor_type) "
            "VALUES('raw(51)','raw')",nullptr,nullptr,nullptr),SQLITE_OK);
        auto lease=use->Wallet().AcquireDatabaseLease();
        EXPECT_EQ(lease->SealedFreshOrdinaryBirthHeight(lease->Session()),std::nullopt);
    }
}

TEST(WalletFreshBirth, FundedPrebirthImportedKeyForcesHistoricalReplay) {
    CanonicalRecoveryFixture f(false,false);
    std::array<uint8_t,32> secret{},internal{},output{};secret.back()=91;int parity=0;
    ASSERT_TRUE(TaprootKeys::DeriveXOnlyPubkey(secret,internal,parity));
    ASSERT_TRUE(TaprootKeys::ComputeTweakedPubkey(internal,output));
    const auto address=TaprootKeys::CreateTaprootAddress(output,"rdin");
    ASSERT_FALSE(address.empty());
    BlockAssembler assembler(&f.f.db);WireOrchardAssembler(assembler,f.f);
    const auto block=assembler.CreateOrchardBlock(address);
    ASSERT_TRUE(bool(block));
    const auto result=f.Submit(block->WireBytes());
    ASSERT_TRUE(result.accepted() && result.connected);
    const auto coin=f.f.db.getCoin(block->Transactions().front().GetTxid().AsUint256(),0);
    ASSERT_TRUE(coin.ok());
    ASSERT_GT(coin->amount,0);
    const auto birth=block->Height();
    ASSERT_GE(birth,Params().orchard_activation_height);
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().createFromGeneratedBip39("fresh-funded-import",
            WalletManager::GenerateBip39Identity(12,""),"",birth);
        ASSERT_FALSE(use->Wallet().getNewAddress().empty());
        ASSERT_EQ(use->Wallet().importPrivateKey(
            std::vector<uint8_t>(secret.begin(),secret.end()),"funded before birth"),address);
        auto lease=use->Wallet().AcquireDatabaseLease();
        EXPECT_EQ(lease->SealedFreshBirthHeight(lease->Session()),
            std::optional<uint32_t>(birth));
        EXPECT_EQ(lease->SealedFreshOrdinaryBirthHeight(lease->Session()),std::nullopt);
    }
    // The pre-activation body is required only by a historical replay. A
    // falsely applied fresh shortcut would enroll and silently omit the coin.
    ASSERT_EQ(f.f.db.deleteBlock(f.f.token,f.f.blocks[50].GetHash()),Status::Ok);
    std::string error;
    EXPECT_EQ(RecoverActiveOnV3WithoutPreactivationBody(f,"funded-import-v3-index",error),
        WalletService::CanonicalRecovery::Deferred) << error;
    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto lease=use->Wallet().AcquireDatabaseLease();
    EXPECT_EQ(lease->NativeV3TransparentState(),WalletManager::NativeV3State::Pending);
}

namespace {
// Enroll the active wallet on a full-archive v3 metadata index after block
// 50's body was deleted. Any genesis replay must read it and defer.
WalletService::CanonicalRecovery RecoverActiveOnV3WithoutPreactivationBody(
        CanonicalRecoveryFixture& f,const char* index_name,std::string& error) {
    const auto index_path=f.f.path/index_name;
    { UTXOIndex v2(index_path.string());if(!v2.Initialize())throw std::runtime_error("v2 index"); }
    (void)UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    auto metadata=std::make_unique<UTXOIndex>(index_path.string());
    if(!metadata->InitializeFullArchiveV3MetadataOnly())throw std::runtime_error("v3 index");
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().setUTXOIndex(nullptr);
        use->Wallet().DisableLegacyRescansForFullArchiveV3();
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto replacement=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(source,std::move(original));
            (void)replacement;
        }
    } restore{*f.f.service,ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(metadata))};
    return f.wallet->RecoverActiveWalletFromCanonicalSource(&error);
}
} // namespace

// Issue #939: a fresh wallet born at/after activation enrolls on a full-archive
// v3 node through the native route without the genesis replay (proved by a
// missing pre-activation body that any replay must read). Restored and
// pre-activation-born wallets still replay, so they begin native enrollment
// and then defer on that missing body. With the body present the same
// restored wallet enrolls (positive control), and a tampered birth record
// fails closed even with every body present.
TEST(WalletFreshBirth, FreshWalletEnrollsWithoutGenesisReplay) {
    enum class Kind { FreshAtActivation, Restored, FreshBelowActivation, TamperedFresh };
    struct Case { const char* name; Kind kind; bool delete_body; bool enrolls; };
    for(const auto& c:{Case{"fresh at activation, body deleted",Kind::FreshAtActivation,true,true},
                       Case{"restored, body deleted",Kind::Restored,true,false},
                       Case{"fresh below activation, body deleted",Kind::FreshBelowActivation,true,false},
                       Case{"restored, body present (positive control)",Kind::Restored,false,true},
                       Case{"tampered fresh record, body present",Kind::TamperedFresh,false,false}}) {
        SCOPED_TRACE(c.name);
        CanonicalRecoveryFixture f(false,false);
        (void)f.MineToWallet();
        ASSERT_GE(f.f.service->GetActiveTip()->height,Params().orchard_activation_height);
        if(c.delete_body)ASSERT_EQ(f.f.db.deleteBlock(f.f.token,f.f.blocks[50].GetHash()),Status::Ok);
        {
            auto use=WalletService::AcquireWalletUse(f.wallet);
            const auto activation=Params().orchard_activation_height;
            if(c.kind==Kind::FreshAtActivation || c.kind==Kind::TamperedFresh)use->Wallet().createFromGeneratedBip39(
                "fresh-v3",WalletManager::GenerateBip39Identity(12,""),"",activation);
            else if(c.kind==Kind::Restored)use->Wallet().createFromBip39("fresh-v3",
                "legal winner thank year wave sausage worth useful legal winner thank yellow","");
            else use->Wallet().createFromGeneratedBip39("fresh-v3",
                WalletManager::GenerateBip39Identity(12,""),"",activation-1);
            ASSERT_FALSE(use->Wallet().getNewAddress().empty());
            if(c.kind==Kind::TamperedFresh) {
                // Always CHANGE the last byte: a fixed '00' is a no-op when the
                // seal already ends in '00' (~1/256), leaving a valid record.
                auto* db=use->Wallet().getCurrentDatabase();
                const auto sealed_value=[&] {
                    sqlite3_stmt* q=nullptr;std::string v;
                    if(sqlite3_prepare_v2(db,"SELECT value FROM settings WHERE key='wallet_fresh_birth_v1'",-1,&q,nullptr)==SQLITE_OK &&
                       sqlite3_step(q)==SQLITE_ROW)
                        v.assign(reinterpret_cast<const char*>(sqlite3_column_text(q,0)),sqlite3_column_bytes(q,0));
                    sqlite3_finalize(q);return v;
                };
                const auto before_tamper=sealed_value();
                ASSERT_FALSE(before_tamper.empty());
                ASSERT_EQ(sqlite3_exec(db,
                    "UPDATE settings SET value=substr(value,1,length(value)-2)||"
                    "CASE WHEN substr(value,-2)='00' THEN '01' ELSE '00' END "
                    "WHERE key='wallet_fresh_birth_v1'",nullptr,nullptr,nullptr),SQLITE_OK);
                ASSERT_EQ(sqlite3_changes(db),1);
                ASSERT_NE(sealed_value(),before_tamper) << "tamper must change the sealed record";
            }
        }
        std::string error;
        const auto outcome=RecoverActiveOnV3WithoutPreactivationBody(f,"fresh-v3-index",error);
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        // Native wallets never take (or write) the legacy class marker.
        EXPECT_EQ(lease->LegacyTransparentState(),WalletManager::LegacyTransparentState::Absent);
        if(c.enrolls) {
            EXPECT_EQ(outcome,WalletService::CanonicalRecovery::AppliedPrefix) << error;
            EXPECT_EQ(lease->NativeV3TransparentState(),WalletManager::NativeV3State::Complete);
            EXPECT_NO_THROW(lease->RequireOrchardWalletReady());
        } else {
            EXPECT_EQ(outcome,WalletService::CanonicalRecovery::Deferred)
                << "a wallet without verified fresh proof must still replay from genesis";
            // Begin ran (the Orchard owner is no longer a refusal); only the
            // replay deferred, so the wallet stays fail-closed Pending.
            EXPECT_EQ(lease->NativeV3TransparentState(),WalletManager::NativeV3State::Pending);
        }
        lease.reset();
        EXPECT_FALSE(HasLegacyStateColumn(use->Wallet()));
    }
}


// #939 phase 1: a native (Orchard-owner) wallet enrolls on a full-archive v3
// node in its own durable class. It keeps Orchard readiness and its full
// wallet scope, cannot grow its guarded script domain after Complete, and
// receives on a pre-derived pool address through per-block v3 delivery.
TEST(WalletV3NativeRoute, GeneratedWalletEnrollsNativeAndReceivesOnPool) {
    CanonicalRecoveryFixture f(false,false);   // create(): Orchard owner
    const auto first=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    NativeV3IndexScope v3(f,"v3-native-route-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    std::string pooled;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto& wallet=use->Wallet();
        {
            auto lease=wallet.AcquireDatabaseLease();
            EXPECT_EQ(lease->NativeV3TransparentState(),WalletManager::NativeV3State::Complete);
            EXPECT_EQ(lease->LegacyTransparentState(),WalletManager::LegacyTransparentState::Absent);
            EXPECT_NO_THROW(lease->RequireOrchardWalletReady());
        }
        EXPECT_FALSE(HasLegacyStateColumn(wallet));
        // Pool: Taproot external 0..19, each with its exact issuance path.
        EXPECT_EQ(NativeTestCount(wallet,"SELECT count(DISTINCT idx) FROM addresses "
            "WHERE account=0 AND change=0 AND idx BETWEEN 0 AND 19"),20);
        EXPECT_EQ(NativeTestCount(wallet,"SELECT count(*) FROM addresses a JOIN watch_scripts w "
            "ON lower(hex(w.script_pubkey))=lower(a.script_pubkey) AND w.path=('m/86''/1448''/0''/0/'||a.idx) "
            "WHERE a.account=0 AND a.change=0 AND a.idx BETWEEN 0 AND 19"),20);
        pooled=NativePoolAddress(wallet,7);
        EXPECT_EQ(wallet.getBlockchainHeight(),102u);
        // Complete freezes the guarded script domain.
        EXPECT_TRUE(wallet.getNewAddress().empty());
        EXPECT_TRUE(wallet.getNewChangeAddress().empty());
    }
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    const auto balance=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(balance.isMember("error")) << balance.toStyledString();
    EXPECT_FALSE(balance.isMember("wallet_scope")) << balance.toStyledString();
    // Native sends exist now: the balance is advertised as sendable in its
    // own scope (the only coin here is an immature coinbase, so 0 spendable).
    EXPECT_TRUE(balance["send_ready"].asBool()) << balance.toStyledString();
    EXPECT_EQ(balance["send_scope"].asString(),"transparent_native_v3");
    EXPECT_FALSE(balance.isMember("send_unavailable_code")) << balance.toStyledString();
    EXPECT_TRUE(balance["spendable"].isNumeric()) << balance.toStyledString();
    const auto native_info=rpc_context_wallet_getwalletinfo(request,din::obj());
    EXPECT_TRUE(native_info["send_ready"].asBool()) << native_info.toStyledString();
    EXPECT_EQ(native_info["send_scope"].asString(),"transparent_native_v3");
    EXPECT_NEAR(balance["total"].asDouble(),double(first)/1e8,1e-8);
    // With no mature coin the send refuses before any change selection or
    // staging, and derives nothing.
    din::Json send;send["address"]=pooled;send["amount"]=0.1;
    const auto sent=rpc_context_wallet_sendtoaddress(request,send);
    EXPECT_TRUE(sent.isMember("error")) << sent.toStyledString();
    EXPECT_FALSE(sent.isMember("txid"));
    EXPECT_TRUE(f.wallet->get().getPendingPayments().empty());
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM addresses"),2*WalletManager::kNativeV3ReceivePool);
    // No Orchard delivery on v3 yet: shielded state is refused, not opened.
    registerShieldedWalletMethods();
    const auto* shielded_balance=g_rpcRegistry.lookup("wallet.shieldedbalance");
    ASSERT_NE(shielded_balance,nullptr);
    const auto shielded=(*shielded_balance)(request,din::obj());
    EXPECT_EQ(shielded["error_code"].asString(),"wallet_native_shielded_unavailable_on_v3")
        << shielded.toStyledString();
    // Phase 2: getnewaddress hands out the next unissued pooled script
    // (issuance writes only the unguarded pool table; receipts checked below).
    const auto address=rpc_context_wallet_getnewaddress(request,din::obj());
    EXPECT_FALSE(address.isMember("error")) << address.toStyledString();
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM addresses WHERE account=0 AND change=0 AND address='"+
        address["address"].asString()+"'"),1) << "issued from the pool, nothing derived";
    // A label on an unissued pool script (an UPDATE of the guarded addresses
    // table in the legacy path) is refused.
    din::Json label(Json::arrayValue);label.append(pooled);label.append("savings");
    const auto labelled=rpc_context_wallet_setlabel(request,label);
    EXPECT_TRUE(labelled.isMember("error")) << labelled.toStyledString();
    EXPECT_FALSE(labelled.isMember("success"));
    // Phase 3: a native-complete wallet's Orchard accounts are delivered on
    // v3, so its Orchard binding is issued (Orchard spends refuse separately).
    din::Json binding;binding["wallet_name"]="canonical-recovery";
    const auto bound=rpc_context_wallet_orchard_getwalletbinding(request,binding);
    EXPECT_FALSE(bound.isMember("error_code")) << bound.toStyledString();
    EXPECT_TRUE(bound.isMember("wallet_binding"));
    // Both receipts survived the refused issuance, label and binding.
    const auto still=rpc_context_wallet_getbalance(request,din::obj());
    EXPECT_FALSE(still.isMember("error")) << still.toStyledString();

    f.receive_address=pooled;
    const auto second=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto indexed=RuntimeIndexDelivery::ReadForWalletV3(use->Wallet(),index->Index(),session);
        const auto ordinary=RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session);
        ASSERT_TRUE(indexed);ASSERT_TRUE(ordinary);
        EXPECT_EQ(indexed->cursor,ordinary->cursor);
        EXPECT_EQ(indexed->tip_height,103u);
        EXPECT_EQ(use->Wallet().getBlockchainHeight(),103u);
        EXPECT_EQ(NativeTestCount(use->Wallet(),"SELECT count(*) FROM utxos WHERE address='"+pooled+"'"),1);
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->NativeV3TransparentState(),
            WalletManager::NativeV3State::Complete);
    }
    const auto after=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(after.isMember("error")) << after.toStyledString();
    EXPECT_NEAR(after["total"].asDouble(),double(first+second)/1e8,1e-8);
}

// #939 phase 1: native receipts survive a full service/index restart, and a
// LOCKED native-complete wallet keeps receiving per-block delivery (only
// enrollment needs the seed).
TEST(WalletV3NativeRoute, NativeCompleteSurvivesRestartAndDeliversWhileLocked) {
    CanonicalRecoveryFixture f(true,false);
    const auto first=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    NativeV3IndexScope v3(f,"v3-native-restart-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    RuntimeOutboxCursor h102;
    std::string pooled;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto indexed=RuntimeIndexDelivery::ReadForWalletV3(use->Wallet(),index->Index(),session);
        ASSERT_TRUE(indexed);h102=indexed->cursor;
        pooled=NativePoolAddress(use->Wallet(),3);
    }
    f.wallet->Stop();
    f.context.wallet.reset();
    f.wallet.reset();
    f.wallet=std::make_shared<WalletService>();
    f.context.wallet=f.wallet;
    auto reopened=std::make_unique<UTXOIndex>(v3.path.string());
    ASSERT_TRUE(reopened->InitializeFullArchiveV3MetadataOnly());
    auto closed=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(*f.f.service,std::move(reopened));
    ASSERT_TRUE(closed);closed.reset();
    ASSERT_TRUE(f.wallet->Init(f.context));
    ASSERT_TRUE(f.wallet->Start());
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        ASSERT_EQ(use->Wallet().getCurrentWalletName(),"canonical-recovery");
        EXPECT_TRUE(use->Wallet().isLocked());
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->NativeV3TransparentState(),
            WalletManager::NativeV3State::Complete);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto indexed=RuntimeIndexDelivery::ReadForWalletV3(use->Wallet(),index->Index(),session);
        const auto ordinary=RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session);
        ASSERT_TRUE(indexed);ASSERT_TRUE(ordinary);
        EXPECT_EQ(indexed->cursor,h102);
        EXPECT_EQ(ordinary->cursor,h102);
        EXPECT_EQ(use->Wallet().getBlockchainHeight(),102u);
    }
    const auto reopened_balance=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(reopened_balance.isMember("error")) << reopened_balance.toStyledString();
    EXPECT_FALSE(reopened_balance.isMember("wallet_scope"));
    EXPECT_NEAR(reopened_balance["total"].asDouble(),double(first)/1e8,1e-8);

    f.receive_address=pooled;
    const auto second=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_TRUE(use->Wallet().isLocked());
        EXPECT_EQ(use->Wallet().getBlockchainHeight(),103u);
    }
    const auto delivered=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(delivered.isMember("error")) << delivered.toStyledString();
    EXPECT_NEAR(delivered["total"].asDouble(),double(first+second)/1e8,1e-8);
    f.wallet->Stop();
}

// #939 phase 1: the runtime worker defers a locked, unenrolled native wallet
// without starting a replay, but keeps delivering to a LOCKED native-complete
// wallet (a native wallet's legacy column is Absent even when complete).
TEST(WalletV3NativeRoute, WorkerDefersLockedUnenrolledAndDeliversLockedComplete) {
    CanonicalRecoveryFixture f(true,false);
    const auto first=f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-worker-index");
    WalletService::AcquireWalletUse(f.wallet)->Wallet().lockWallet();
    RuntimeDeliveryWorker worker(f.f.service,f.wallet,
        RuntimeDeliveryWorker::Limits{1,std::chrono::milliseconds(20)});
    const auto wait=[&](const auto& predicate) {
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        for(;;) {
            const auto report=worker.Snapshot();
            if(predicate(report))return report;
            if(std::chrono::steady_clock::now()>=deadline)
                throw std::runtime_error("native v3 worker did not reach expected state");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    worker.Start();
    const auto locked=wait([](const auto& report){return report.slices>0;});
    worker.Stop();
    EXPECT_EQ(locked.wallet,RuntimeDeliveryWorker::WalletOutcome::Deferred);
    EXPECT_EQ(locked.wallet_recovery_attempts,0u) << "a locked native wallet must not start a replay";
    std::string pooled;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->NativeV3TransparentState(),
            WalletManager::NativeV3State::Absent);
        use->Wallet().unlockWallet("canonical-fixture-pass",0);
    }
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        pooled=NativePoolAddress(use->Wallet(),11);
        use->Wallet().lockWallet();
    }
    f.receive_address=pooled;
    const auto second=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
    worker.Start();
    const auto delivered=wait([](const auto& report) {
        return report.wallet==RuntimeDeliveryWorker::WalletOutcome::AppliedPrefix;
    });
    worker.Stop();
    ASSERT_TRUE(delivered.wallet_head);
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_TRUE(use->Wallet().isWalletLocked());
    EXPECT_EQ(use->Wallet().getBlockchainHeight(),103u);
    EXPECT_NEAR(use->Wallet().getBalance().total,double(first+second)/1e8,1e-8);
}

// #939 phase 1: an interrupted native reconcile (index receipt committed,
// ordinary receipt not) stays fail-closed Pending, refuses reads, and the
// next pass resumes from the proved index receipt to Complete.
TEST(WalletV3NativeRoute, InterruptedNativeReconcileStaysPendingThenResumes) {
    CanonicalRecoveryFixture f(false,false);
    const auto first=f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-interrupted-index");
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        std::string identity;
        {
            auto lease=use->Wallet().AcquireDatabaseLease();
            identity=lease->EnsureDeliveryIdentity();
            EXPECT_EQ(lease->BeginNativeTransparentMigrationV3(index->Index(),session),identity)
                << "native enrollment keeps the existing delivery identity";
            EXPECT_EQ(lease->NativeV3TransparentState(),WalletManager::NativeV3State::Pending);
            EXPECT_THROW((void)lease->BeginNativeTransparentMigrationV3(index->Index(),session),std::exception);
            EXPECT_THROW((void)lease->BeginLegacyTransparentMigrationV3(index->Index(),session),std::exception);
        }
        // v8.2.4: the owed P2MR pool fill precedes coverage (the reconcile
        // refuses while it is owed); the worker does this before coverage.
        FillNativeP2MRTargetsV3(use->Wallet(),session);
        EXPECT_FALSE(HasLegacyStateColumn(use->Wallet()));
        EXPECT_TRUE(HasNativeStateColumn(use->Wallet()));
        EXPECT_TRUE(use->Wallet().getNewAddress().empty()) << "Pending freezes the script domain";
        {
            // A pending wallet may issue a read-only binding so mobile can
            // observe recovery progress. Its Orchard balance remains frozen
            // until native reconcile completes.
            ExecutionContext pending_request;pending_request.daemon=&f.context;
            pending_request.walletName="canonical-recovery";
            din::Json binding;binding["wallet_name"]="canonical-recovery";
            const auto bound=rpc_context_wallet_orchard_getwalletbinding(pending_request,binding);
            ASSERT_FALSE(bound.isMember("error")) << bound.toStyledString();
            ASSERT_TRUE(bound.isMember("wallet_binding"));
            RegisterOrchardAccountRpc();
            const auto* balance_handler=g_rpcRegistry.lookup("wallet.orchard.getbalance");
            ASSERT_NE(balance_handler,nullptr);
            din::Json balance_request=din::obj();
            balance_request["account"]=0;
            balance_request["wallet_binding"]=bound["wallet_binding"];
            const auto private_balance=(*balance_handler)(pending_request,balance_request);
            EXPECT_EQ(private_balance["error_code"].asString(),
                      "wallet_native_shielded_unavailable_on_v3") << private_balance.toStyledString();
            EXPECT_FALSE(private_balance.isMember("confirmed_una"));
        }
        const auto coverage=f.f.service->getRuntimeWalletCoverageV3(use->Wallet(),session,index->Index());
        ASSERT_TRUE(coverage.ok()) << static_cast<int>(coverage.status());
        int commits=0;
        EXPECT_THROW(RuntimeOrdinaryDelivery::ReconcileNativeTransparentCoverageV3(
            use->Wallet(),index->Index(),**coverage,[&](const auto& commit) {
                auto selected=f.f.service->AcquireBlockIngressActivationLock();
                if(++commits==2)throw std::runtime_error("injected ordinary commit failure");
                commit();
            }),std::runtime_error);
        EXPECT_EQ(commits,2);
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->NativeV3TransparentState(),
            WalletManager::NativeV3State::Pending);
        EXPECT_TRUE(RuntimeIndexDelivery::ReadForWalletV3(use->Wallet(),index->Index(),session));
        EXPECT_FALSE(RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session));
    }
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    const auto pending=rpc_context_wallet_getbalance(request,din::obj());
    EXPECT_EQ(pending["error_code"].asString(),"wallet_balance_not_current") << pending.toStyledString();
    EXPECT_FALSE(pending.isMember("total"));
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_EQ(WalletService::AcquireWalletUse(f.wallet)->Wallet().AcquireDatabaseLease()->NativeV3TransparentState(),
        WalletManager::NativeV3State::Complete);
    const auto complete=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(complete.isMember("error")) << complete.toStyledString();
    EXPECT_NEAR(complete["total"].asDouble(),double(first)/1e8,1e-8);
}

// #939 phase 1: the native reconcile captures the Orchard ownership inventory
// before its index commit and re-authenticates it in the ordinary commit. A
// change in between (here the catalog row vanishes inside the index phase's
// wallet transaction) refuses before the ordinary commit; the wallet stays
// fail-closed Pending.
TEST(WalletV3NativeRoute, OrchardOwnershipChangeDuringReconcileStaysPending) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-orchard-change-index");
    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
    const auto session=use->Wallet().AcquireDatabaseLease()->Session();
    {
        auto lease=use->Wallet().AcquireDatabaseLease();
        ASSERT_FALSE(lease->BeginNativeTransparentMigrationV3(index->Index(),session).empty());
    }
    FillNativeP2MRTargetsV3(use->Wallet(),session);  // v8.2.4: owed before coverage
    const auto coverage=f.f.service->getRuntimeWalletCoverageV3(use->Wallet(),session,index->Index());
    ASSERT_TRUE(coverage.ok()) << static_cast<int>(coverage.status());
    int commits=0;
    EXPECT_THROW(RuntimeOrdinaryDelivery::ReconcileNativeTransparentCoverageV3(
        use->Wallet(),index->Index(),**coverage,[&](const auto& commit) {
            auto selected=f.f.service->AcquireBlockIngressActivationLock();
            if(++commits==1)
                OrchardAdmissionFixture::Require(sqlite3_exec(use->Wallet().getCurrentDatabase(),
                    "DELETE FROM settings WHERE key='orchard_account_catalog_v1'",nullptr,nullptr,nullptr)==SQLITE_OK);
            commit();
        }),std::runtime_error);
    EXPECT_EQ(commits,1) << "the ordinary commit must refuse before its source commit";
    EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->NativeV3TransparentState(),
        WalletManager::NativeV3State::Pending);
    EXPECT_FALSE(RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session));
}

// #939 phase 1: a legacy (no Orchard owner) wallet keeps the legacy route,
// its legacy-only scope, and never acquires the native class column.
TEST(WalletV3NativeRoute, LegacyWalletKeepsLegacyRoute) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-legacy-still-legacy-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        EXPECT_EQ(lease->LegacyTransparentState(),WalletManager::LegacyTransparentState::Complete);
        EXPECT_EQ(lease->NativeV3TransparentState(),WalletManager::NativeV3State::Absent);
        lease.reset();
        EXPECT_FALSE(HasNativeStateColumn(use->Wallet()));
    }
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    const auto balance=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(balance.isMember("error")) << balance.toStyledString();
    EXPECT_EQ(balance["wallet_scope"].asString(),"legacy_transparent_only");
    // Phase 2 leaves the legacy class alone: no pool, no pooled issuance.
    const auto address=rpc_context_wallet_getnewaddress(request,din::obj());
    EXPECT_EQ(address["error_code"].asString(),"wallet_transparent_only_address_unavailable")
        << address.toStyledString();
    EXPECT_FALSE(address.isMember("address"));
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM sqlite_master WHERE name='native_v3_address_pool'"),0);
    std::string unused;
    ASSERT_NE(f.wallet->RecoverActiveWalletFromCanonicalSource(&unused),WalletService::CanonicalRecovery::Deferred) << unused;
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM sqlite_master WHERE name='native_v3_address_pool'"),0);
}

TEST(WalletV3ColdRestart, NamedWalletReceiptsSurviveFreshServiceAndIndexHandles) {
    CanonicalRecoveryFixture f(true,true);
    const auto [historical_amount,historical_total]=f.PrepareFundedHistoricalWallet();
    (void)historical_amount;
    f.DowngradeToPreIdentityTransparentWallet();
    const auto first_amount=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);

    const auto index_path=f.f.path/"v3-cold-restart-index";
    { UTXOIndex v2(index_path.string());ASSERT_TRUE(v2.Initialize()); }
    const auto upgraded=UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    ASSERT_TRUE(std::filesystem::is_regular_file(upgraded.rollback_backup));
    auto metadata=std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(metadata->InitializeFullArchiveV3MetadataOnly());
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().setUTXOIndex(nullptr);
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto replacement=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
                source,std::move(original));
            (void)replacement;
        }
    } restore{*f.f.service,ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(metadata))};

    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    RuntimeOutboxCursor h102_cursor;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto indexed=RuntimeIndexDelivery::ReadForWalletV3(
            use->Wallet(),index->Index(),session);
        const auto ordinary=RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session);
        ASSERT_TRUE(indexed);ASSERT_TRUE(ordinary);
        EXPECT_EQ(indexed->cursor,ordinary->cursor);
        EXPECT_EQ(indexed->tip_height,102u);
        h102_cursor=indexed->cursor;
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
            WalletManager::LegacyTransparentState::Complete);
        EXPECT_NEAR(use->Wallet().getBalance().total,
            historical_total+double(first_amount)/100000000.0,0.00000001);
    }

    // Destroy both process-local owners and reopen the same named wallet and
    // metadata index from disk. Its authenticated H102 receipts must survive
    // without relying on the old WalletService or SQLite connection.
    f.wallet->Stop();
    f.context.wallet.reset();
    f.wallet.reset();
    // Keep the fixture owner valid even if reopening the index fails below.
    f.wallet=std::make_shared<WalletService>();
    f.context.wallet=f.wallet;
    auto reopened=std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(reopened->InitializeFullArchiveV3MetadataOnly());
    auto closed=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(reopened));
    ASSERT_TRUE(closed);
    EXPECT_TRUE(closed->IsFullArchiveV3MetadataOnly());
    closed.reset();
    ASSERT_TRUE(f.wallet->Init(f.context));
    ASSERT_TRUE(f.wallet->Start());
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        EXPECT_EQ(use->Wallet().getCurrentWalletName(),"canonical-recovery");
        EXPECT_TRUE(use->Wallet().isLocked());
        EXPECT_EQ(use->Wallet().getUTXOIndex(),nullptr);
        EXPECT_TRUE(use->Wallet().LegacyRescansDisabledForFullArchiveV3());
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto indexed=RuntimeIndexDelivery::ReadForWalletV3(
            use->Wallet(),index->Index(),session);
        const auto ordinary=RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session);
        ASSERT_TRUE(indexed);ASSERT_TRUE(ordinary);
        EXPECT_EQ(indexed->cursor,h102_cursor);
        EXPECT_EQ(ordinary->cursor,h102_cursor);
        EXPECT_EQ(indexed->tip_height,102u);
        EXPECT_EQ(ordinary->tip_height,102u);
        EXPECT_EQ(use->Wallet().getBlockchainHeight(),102u);
        EXPECT_NEAR(use->Wallet().getBalance().total,
            historical_total+double(first_amount)/100000000.0,0.00000001);
        const auto rpc_balance=rpc_context_wallet_getbalance(request,din::obj());
        EXPECT_FALSE(rpc_balance.isMember("error")) << rpc_balance.toStyledString();
        EXPECT_NEAR(rpc_balance["total"].asDouble(),
            historical_total+double(first_amount)/100000000.0,0.00000001);
        din::Json mined_request=din::obj();mined_request["type"]="mined";
        const auto persisted=rpc_context_wallet_listtransactions(request,mined_request);
        ASSERT_TRUE(persisted.isArray()) << persisted.toStyledString();
        ASSERT_EQ(persisted.size(),1u);
        EXPECT_EQ(persisted[0]["height"].asUInt(),102u);
        use->Wallet().unlockWallet("canonical-fixture-pass",0);
    }
    const auto next_amount=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto indexed=RuntimeIndexDelivery::ReadForWalletV3(
            use->Wallet(),index->Index(),session);
        const auto ordinary=RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session);
        ASSERT_TRUE(indexed);ASSERT_TRUE(ordinary);
        EXPECT_EQ(indexed->cursor,ordinary->cursor);
        EXPECT_EQ(indexed->tip_height,103u);
        EXPECT_EQ(ordinary->tip_height,103u);
        EXPECT_EQ(use->Wallet().getBlockchainHeight(),103u);
        EXPECT_NEAR(use->Wallet().getBalance().total,
            historical_total+double(first_amount+next_amount)/100000000.0,0.00000001);
        din::Json mined_request=din::obj();mined_request["type"]="mined";
        const auto mined=rpc_context_wallet_listtransactions(request,mined_request);
        ASSERT_TRUE(mined.isArray()) << mined.toStyledString();
        ASSERT_EQ(mined.size(),2u);
    }
    f.wallet->Stop(); // Stop before restoring the fixture's original v2 handle.
}

// The full-archive wallet route must recover through the authenticated v3
// metadata handle without binding that handle to legacy wallet writers. The
// existing v2 canonical-recovery fixture supplies real preactivation history,
// a typed Orchard block and the selected outbox. This test stays RED until the
// production WalletService/ChainstateService route composes those sources.
TEST(WalletV3RecoveryRoute, LegacyNamedWalletRecoversTypedCoinbaseWithoutV2IndexBinding) {
    CanonicalRecoveryFixture f(false,true);
    const auto [historical_amount,historical_total]=f.PrepareFundedHistoricalWallet();
    (void)historical_amount;
    f.DowngradeToPreIdentityTransparentWallet();
    const auto first_address=f.receive_address;
    const auto mined_amount=f.MineToWallet();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().create("second-legacy-wallet");
        f.receive_address=use->Wallet().getNewAddress();
        ASSERT_NE(f.receive_address,first_address);
    }
    f.DowngradeToPreIdentityTransparentWallet();
    const auto second_mined_amount=f.MineToWallet();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().open("canonical-recovery");
    }
    f.receive_address=first_address;
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);

    const auto index_path=f.f.path/"v3-route-legacy-wallet-index";
    { UTXOIndex v2(index_path.string());ASSERT_TRUE(v2.Initialize()); }
    const auto old_script=DecodeWitnessAddress(first_address,"rdin");
    ASSERT_TRUE(old_script.is_valid);
    sqlite3* raw=nullptr;
    ASSERT_EQ(sqlite3_open_v2(index_path.string().c_str(),&raw,SQLITE_OPEN_READWRITE,nullptr),SQLITE_OK);
    sqlite3_stmt* stale=nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(raw,
        "INSERT INTO wallet_utxos(txid,vout,value,spk,path,height,is_coinbase) "
        "VALUES(?,0,1,?,'m/86/1448/0/0/0',101,0)",-1,&stale,nullptr),SQLITE_OK);
    const std::string stale_txid(64,'e');
    ASSERT_EQ(sqlite3_bind_text(stale,1,stale_txid.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_blob(stale,2,old_script.script_pubkey.data(),
        int(old_script.script_pubkey.size()),SQLITE_TRANSIENT),SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stale),SQLITE_DONE);
    sqlite3_finalize(stale);
    ASSERT_EQ(sqlite3_close(raw),SQLITE_OK);
    const auto upgraded=UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    ASSERT_TRUE(std::filesystem::is_regular_file(upgraded.rollback_backup));
    auto v3=std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(v3->InitializeFullArchiveV3MetadataOnly());
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        // A v3 handle is metadata-only; binding it as the old address/UTXO
        // writer is exactly the route this regression must prevent.
        use->Wallet().setUTXOIndex(nullptr);
        auto lease=use->Wallet().AcquireDatabaseLease();
        ASSERT_EQ(lease->LegacyTransparentState(),WalletManager::LegacyTransparentState::Absent);
        ASSERT_EQ(use->Wallet().getBlockchainHeight(),101u);
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto v3=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(source,std::move(original));
            (void)v3;
        }
    } restore{*f.f.service,ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(v3))};

    // Both old named wallets are Absent here. Production recovery must first
    // enroll each with its own authenticated identity, then capture through
    // the v3 route. A test-side BeginLegacyTransparentMigration would mask
    // precisely the route this regression is intended to exercise.
    std::string error;
    const auto result=f.wallet->RecoverActiveWalletFromCanonicalSource(&error);
    ASSERT_EQ(result,WalletService::CanonicalRecovery::AppliedPrefix) << error;
    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
    const auto session=use->Wallet().AcquireDatabaseLease()->Session();
    const auto indexed=RuntimeIndexDelivery::ReadForWalletV3(use->Wallet(),index->Index(),session);
    const auto ordinary=RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session);
    ASSERT_TRUE(indexed);ASSERT_TRUE(ordinary);
    EXPECT_EQ(indexed->cursor,ordinary->cursor);
    EXPECT_EQ(indexed->tip_height,103u);
    EXPECT_EQ(ordinary->tip_height,103u);
    EXPECT_EQ(ordinary->tip_hash,f.f.service->GetActiveTip()->hash);
    EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
        WalletManager::LegacyTransparentState::Complete);
    EXPECT_EQ(use->Wallet().getBlockchainHeight(),103u);
    const auto balance=use->Wallet().getBalance();
    EXPECT_NEAR(balance.total,historical_total+double(mined_amount)/100000000.0,0.00000001);
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    // A Complete v3 receipt authenticates the transparent address inventory,
    // not the legacy P2MR sidecar. Open() creates its SQLite file on reads.
    const auto p2mr_path=std::filesystem::path(
        f.wallet->get().GetV7P2MRStorePath());
    ASSERT_FALSE(std::filesystem::exists(p2mr_path));
    const auto listed=rpc_context_wallet_listaddresses(request,din::obj());
    ASSERT_TRUE(listed.isArray()) << listed.toStyledString();
    EXPECT_FALSE(std::filesystem::exists(p2mr_path));
    for(const auto& row:listed)EXPECT_NE(row["type"].asString(),"p2mr");

    // A global asset registry can contain rows that have no v3 owner receipt.
    // Even a matching wallet address must not turn those rows into a reported
    // wallet balance in this transparent-only scope.
    struct AssetRegistryCleanup { ~AssetRegistryCleanup(){assets::ShutdownAssetRegistry();} } asset_cleanup;
    assets::InitAssetRegistry((f.f.path/"v3-unreceipted-assets.sqlite").string());
    assets::AssetUTXO unreceipted{};
    unreceipted.txid=std::string(64,'a');
    unreceipted.asset_id.fill(0x42);
    unreceipted.amount=123;
    unreceipted.owner_address=f.receive_address;
    unreceipted.height=102;
    ASSERT_TRUE(assets::GetAssetRegistry().addUTXO(unreceipted));
    ASSERT_FALSE(assets::GetAssetRegistry().getAddressBalances(f.receive_address).empty());
    const auto scoped_balance=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(scoped_balance.isMember("error")) << scoped_balance.toStyledString();
    EXPECT_EQ(scoped_balance["wallet_scope"].asString(),"legacy_transparent_only");
    EXPECT_FALSE(scoped_balance.isMember("assets")) << scoped_balance.toStyledString();
    EXPECT_FALSE(scoped_balance.isMember("asset_count")) << scoped_balance.toStyledString();
    din::Json mined_request=din::obj();mined_request["type"]="mined";
    const auto mined=rpc_context_wallet_listtransactions(request,mined_request);
    ASSERT_TRUE(mined.isArray()) << mined.toStyledString();
    ASSERT_EQ(mined.size(),1u);
    EXPECT_EQ(mined[0]["height"].asUInt(),102u);
    EXPECT_TRUE(mined[0]["is_coinbase"].asBool());
    index.reset();use.reset();

    // Once the first wallet has a complete v3 baseline, a new typed Orchard
    // block must extend both receipts and the mined transaction view. This is
    // the normal post-recovery path, separate from the initial H0 scan.
    const auto later_amount=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,104u);
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    RuntimeOutboxCursor h104_cursor;
    {
        auto current=WalletService::AcquireWalletUse(f.wallet);
        auto current_index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto current_session=current->Wallet().AcquireDatabaseLease()->Session();
        const auto current_indexed=RuntimeIndexDelivery::ReadForWalletV3(
            current->Wallet(),current_index->Index(),current_session);
        const auto current_ordinary=RuntimeOrdinaryDelivery::ReadForWallet(
            current->Wallet(),current_session);
        ASSERT_TRUE(current_indexed);ASSERT_TRUE(current_ordinary);
        EXPECT_EQ(current_indexed->cursor,current_ordinary->cursor);
        EXPECT_EQ(current_indexed->tip_height,104u);
        EXPECT_EQ(current_ordinary->tip_height,104u);
        EXPECT_EQ(current->Wallet().getBlockchainHeight(),104u);
        EXPECT_NEAR(current->Wallet().getBalance().total,
            historical_total+double(mined_amount+later_amount)/100000000.0,0.00000001);
        h104_cursor=current_indexed->cursor;
        const auto later_history=rpc_context_wallet_listtransactions(request,mined_request);
        ASSERT_TRUE(later_history.isArray()) << later_history.toStyledString();
        ASSERT_EQ(later_history.size(),2u);
        bool h102=false,h104=false;
        for(const auto& row:later_history) {
            EXPECT_TRUE(row["is_coinbase"].asBool());
            h102|=row["height"].asUInt()==102u;
            h104|=row["height"].asUInt()==104u;
        }
        EXPECT_TRUE(h102);EXPECT_TRUE(h104);
    }

    // Model an interruption between the index commit and ordinary commit for
    // the next event. The canonical retry must recognize the owner-scoped
    // index receipt at H105 and finish only the missing ordinary side.
    BlockAssembler interrupted_assembler(&f.f.db);
    WireOrchardAssembler(interrupted_assembler,f.f);
    const auto interrupted_block=interrupted_assembler.CreateOrchardBlock(f.receive_address);
    ASSERT_TRUE(interrupted_block);
    const auto included=f.Submit(interrupted_block->WireBytes());
    ASSERT_TRUE(included.accepted()&&included.connected) << included.reason;
    const auto interrupted_coin=f.f.db.getCoin(
        interrupted_block->Transactions().front().GetTxid().AsUint256(),0);
    ASSERT_TRUE(interrupted_coin.ok());
    const auto interrupted_amount=interrupted_coin->amount;
    ASSERT_EQ(f.f.service->GetActiveTip()->height,105u);
    const auto pending_page=f.f.service->getRuntimeDeliveryPage(h104_cursor,1);
    ASSERT_TRUE(pending_page.ok()) << static_cast<int>(pending_page.status());
    ASSERT_EQ((*pending_page)->events.size(),1u);
    const auto& interrupted=(*pending_page)->events.front();
    ASSERT_EQ(interrupted.context.height,105u);
    ASSERT_EQ(interrupted.context.block_hash,f.f.service->GetActiveTip()->hash);
    {
        auto selected=f.f.service->AcquireBlockIngressActivationLock();
        auto current=WalletService::AcquireWalletUse(f.wallet);
        auto current_index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto current_session=current->Wallet().AcquireDatabaseLease()->Session();
        const auto staged=RuntimeIndexDelivery::ApplyForWalletV3(
            current->Wallet(),current_index->Index(),current_session,interrupted,
            [&](const auto& commit) {
                const auto checked=ShieldedStateStartupTestAccess::ReadDeliveryPrefix(
                    *f.f.service,(*pending_page)->head);
                if(!checked.ok() || !(*checked)->after_tip ||
                   (*checked)->after_tip->first!=interrupted.context.block_hash ||
                   (*checked)->after_tip->second!=105u ||
                   f.f.service->GetActiveTip()->hash!=interrupted.context.block_hash)
                    throw std::runtime_error("v3 interrupted source changed");
                commit();
            });
        EXPECT_EQ(staged.tip_height,105u);
        const auto staged_index=RuntimeIndexDelivery::ReadForWalletV3(
            current->Wallet(),current_index->Index(),current_session);
        const auto old_ordinary=RuntimeOrdinaryDelivery::ReadForWallet(
            current->Wallet(),current_session);
        ASSERT_TRUE(staged_index);ASSERT_TRUE(old_ordinary);
        EXPECT_EQ(staged_index->tip_height,105u);
        EXPECT_EQ(old_ordinary->tip_height,104u);
        const auto fenced_balance=rpc_context_wallet_getbalance(request,din::obj());
        EXPECT_EQ(fenced_balance["error_code"].asString(),"wallet_balance_not_current")
            << fenced_balance.toStyledString();
    }
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto current=WalletService::AcquireWalletUse(f.wallet);
        auto current_index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto current_session=current->Wallet().AcquireDatabaseLease()->Session();
        const auto completed_index=RuntimeIndexDelivery::ReadForWalletV3(
            current->Wallet(),current_index->Index(),current_session);
        const auto completed_ordinary=RuntimeOrdinaryDelivery::ReadForWallet(
            current->Wallet(),current_session);
        ASSERT_TRUE(completed_index);ASSERT_TRUE(completed_ordinary);
        EXPECT_EQ(completed_index->cursor,completed_ordinary->cursor);
        EXPECT_EQ(completed_index->tip_height,105u);
        EXPECT_EQ(completed_ordinary->tip_height,105u);
        EXPECT_EQ(current->Wallet().getBlockchainHeight(),105u);
        EXPECT_NEAR(current->Wallet().getBalance().total,
            historical_total+double(mined_amount+later_amount+interrupted_amount)/100000000.0,0.00000001);
        const auto completed_history=rpc_context_wallet_listtransactions(request,mined_request);
        ASSERT_TRUE(completed_history.isArray()) << completed_history.toStyledString();
        ASSERT_EQ(completed_history.size(),3u);
    }

    // The same typed body is then disconnected and reconnected. Neither the
    // v3 index nor ordinary history may retain the disconnected reward, and
    // replaying the retained body must restore it exactly once.
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(
        *f.f.service,f.f.service->GetActiveTip()));
    ASSERT_EQ(f.f.service->GetActiveTip()->height,104u);
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto current=WalletService::AcquireWalletUse(f.wallet);
        auto current_index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto current_session=current->Wallet().AcquireDatabaseLease()->Session();
        const auto rolled_index=RuntimeIndexDelivery::ReadForWalletV3(
            current->Wallet(),current_index->Index(),current_session);
        const auto rolled_ordinary=RuntimeOrdinaryDelivery::ReadForWallet(
            current->Wallet(),current_session);
        ASSERT_TRUE(rolled_index);ASSERT_TRUE(rolled_ordinary);
        EXPECT_EQ(rolled_index->cursor,rolled_ordinary->cursor);
        EXPECT_EQ(rolled_index->tip_height,104u);
        EXPECT_EQ(rolled_ordinary->tip_height,104u);
        EXPECT_NEAR(current->Wallet().getBalance().total,
            historical_total+double(mined_amount+later_amount)/100000000.0,0.00000001);
        const auto rolled_history=rpc_context_wallet_listtransactions(request,mined_request);
        ASSERT_TRUE(rolled_history.isArray()) << rolled_history.toStyledString();
        EXPECT_EQ(rolled_history.size(),2u);
    }
    const auto reconnected=f.Submit(interrupted_block->WireBytes());
    ASSERT_TRUE(reconnected.accepted()&&reconnected.connected) << reconnected.reason;
    ASSERT_EQ(f.f.service->GetActiveTip()->height,105u);
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto current=WalletService::AcquireWalletUse(f.wallet);
        auto current_index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto current_session=current->Wallet().AcquireDatabaseLease()->Session();
        const auto restored_index=RuntimeIndexDelivery::ReadForWalletV3(
            current->Wallet(),current_index->Index(),current_session);
        const auto restored_ordinary=RuntimeOrdinaryDelivery::ReadForWallet(
            current->Wallet(),current_session);
        ASSERT_TRUE(restored_index);ASSERT_TRUE(restored_ordinary);
        EXPECT_EQ(restored_index->cursor,restored_ordinary->cursor);
        EXPECT_EQ(restored_index->tip_height,105u);
        EXPECT_EQ(restored_ordinary->tip_height,105u);
        EXPECT_NEAR(current->Wallet().getBalance().total,
            historical_total+double(mined_amount+later_amount+interrupted_amount)/100000000.0,0.00000001);
        const auto restored_history=rpc_context_wallet_listtransactions(request,mined_request);
        ASSERT_TRUE(restored_history.isArray()) << restored_history.toStyledString();
        EXPECT_EQ(restored_history.size(),3u);
    }

    {
        auto second=WalletService::AcquireWalletUse(f.wallet);
        second->Wallet().open("second-legacy-wallet");
        ASSERT_EQ(second->Wallet().getUTXOIndex(),nullptr);
        ASSERT_EQ(second->Wallet().getBlockchainHeight(),101u);
    }
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    auto second=WalletService::AcquireWalletUse(f.wallet);
    auto second_index=ChainstateService::AcquireWalletIndexUse(f.f.service);
    const auto second_session=second->Wallet().AcquireDatabaseLease()->Session();
    const auto second_indexed=RuntimeIndexDelivery::ReadForWalletV3(
        second->Wallet(),second_index->Index(),second_session);
    const auto second_ordinary=RuntimeOrdinaryDelivery::ReadForWallet(
        second->Wallet(),second_session);
    ASSERT_TRUE(second_indexed);ASSERT_TRUE(second_ordinary);
    EXPECT_EQ(second_indexed->cursor,second_ordinary->cursor);
    EXPECT_EQ(second_indexed->tip_height,105u);
    EXPECT_EQ(second_ordinary->tip_hash,f.f.service->GetActiveTip()->hash);
    EXPECT_EQ(second->Wallet().getBlockchainHeight(),105u);
    const auto second_balance=second->Wallet().getBalance();
    EXPECT_NEAR(second_balance.total,double(second_mined_amount)/100000000.0,0.00000001);
    request.walletName="second-legacy-wallet";
    const auto second_history=rpc_context_wallet_listtransactions(request,mined_request);
    ASSERT_TRUE(second_history.isArray()) << second_history.toStyledString();
    ASSERT_EQ(second_history.size(),1u);
    EXPECT_EQ(second_history[0]["height"].asUInt(),103u);
    EXPECT_TRUE(second_history[0]["is_coinbase"].asBool());
    ASSERT_EQ(sqlite3_open_v2(index_path.string().c_str(),&raw,SQLITE_OPEN_READONLY,nullptr),SQLITE_OK);
    sqlite3_stmt* quarantined=nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(raw,
        "SELECT value FROM wallet_utxos_legacy_v2 WHERE txid=? AND vout=0",
        -1,&quarantined,nullptr),SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(quarantined,1,stale_txid.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
    ASSERT_EQ(sqlite3_step(quarantined),SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int64(quarantined,0),1);
    EXPECT_EQ(sqlite3_step(quarantined),SQLITE_DONE);
    sqlite3_finalize(quarantined);
    ASSERT_EQ(sqlite3_prepare_v2(raw,
        "SELECT count(*) FROM wallet_utxos WHERE txid=? AND vout=0",
        -1,&quarantined,nullptr),SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(quarantined,1,stale_txid.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
    ASSERT_EQ(sqlite3_step(quarantined),SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(quarantined,0),0);
    sqlite3_finalize(quarantined);
    ASSERT_EQ(sqlite3_close(raw),SQLITE_OK);
}

// Older wallet writers marked spent coins without recording the spender. A
// full-archive v3 recovery can fill that pair only after its checked replay
// proves the creation and a single spending version. Explicit but incorrect
// metadata must still refuse rather than be silently replaced.
TEST(WalletV3RecoveryRoute, LegacySpentCoinWithoutSpenderRecoversOnlyFromProvedReplay) {
    CanonicalRecoveryFixture f(false,true);
    const auto [historical_amount,historical_total]=f.PrepareFundedHistoricalWallet();
    (void)historical_amount;
    f.DowngradeToPreIdentityTransparentWallet();
    const auto receiver=orchard::WalletKeys::FromSeed(std::array<uint8_t,64>{53},0);
    const auto shield=f.ShieldHistoricalWalletCoin(receiver);
    const auto spender=shield.GetTxid().AsUint256().GetHex();
    (void)f.Mine(shield);
    const auto mined_amount=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
    const auto spent_txid=f.f.blocks.at(101).vtx.at(1).GetTxid().AsUint256().GetHex();

    // Reproduce the historical WalletManager::spendUTXO writer, which set
    // is_spent but left both later-added spender columns NULL.
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        sqlite3_stmt* reset=nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(lease->Database(),
            "UPDATE utxos SET is_spent=0,spent_txid=NULL,spent_height=NULL WHERE txid=? AND vout=0",
            -1,&reset,nullptr),SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_text(reset,1,spent_txid.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
        ASSERT_EQ(sqlite3_step(reset),SQLITE_DONE);
        EXPECT_EQ(sqlite3_changes(lease->Database()),1);
        sqlite3_finalize(reset);
        ASSERT_TRUE(use->Wallet().spendUTXO(spent_txid,0));
        sqlite3_stmt* old_row=nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(lease->Database(),
            "SELECT is_spent,spent_txid,spent_height FROM utxos WHERE txid=? AND vout=0",
            -1,&old_row,nullptr),SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_text(old_row,1,spent_txid.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
        ASSERT_EQ(sqlite3_step(old_row),SQLITE_ROW);
        EXPECT_EQ(sqlite3_column_int(old_row,0),1);
        EXPECT_EQ(sqlite3_column_type(old_row,1),SQLITE_NULL);
        EXPECT_EQ(sqlite3_column_type(old_row,2),SQLITE_NULL);
        sqlite3_finalize(old_row);
    }

    const auto index_path=f.f.path/"v3-legacy-spenderless-index";
    {UTXOIndex v2(index_path.string());ASSERT_TRUE(v2.Initialize());}
    (void)UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    auto metadata=std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(metadata->InitializeFullArchiveV3MetadataOnly());
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().setUTXOIndex(nullptr);
        use->Wallet().DisableLegacyRescansForFullArchiveV3();
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto replacement=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
                source,std::move(original));
            (void)replacement;
        }
    } restore{*f.f.service,ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(metadata))};

    const auto set_spender=[&](const char* sql) {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        sqlite3_stmt* change=nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(lease->Database(),sql,-1,&change,nullptr),SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_text(change,1,spent_txid.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
        ASSERT_EQ(sqlite3_step(change),SQLITE_DONE);
        EXPECT_EQ(sqlite3_changes(lease->Database()),1);
        sqlite3_finalize(change);
    };
    const auto refuse=[&] {
        std::string error;
        EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::Deferred);
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
            WalletManager::LegacyTransparentState::Pending);
        EXPECT_FALSE(RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),
            use->Wallet().AcquireDatabaseLease()->Session()));
    };

    set_spender("UPDATE utxos SET spent_txid='eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee',"
        "spent_height=102 WHERE txid=? AND vout=0");
    refuse(); // A populated but forged spender pair cannot be repaired.
    set_spender("UPDATE utxos SET spent_txid=NULL,spent_height=102 WHERE txid=? AND vout=0");
    refuse(); // One missing member is not the historical NULL/NULL form.
    set_spender("UPDATE utxos SET spent_txid=NULL,spent_height=NULL WHERE txid=? AND vout=0");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto lease=use->Wallet().AcquireDatabaseLease();
    EXPECT_EQ(lease->LegacyTransparentState(),WalletManager::LegacyTransparentState::Complete);
    const auto session=lease->Session();
    lease.reset();
    auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
    EXPECT_TRUE(RuntimeIndexDelivery::ReadForWalletV3(use->Wallet(),index->Index(),session));
    EXPECT_TRUE(RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session));
    lease=use->Wallet().AcquireDatabaseLease();
    sqlite3_stmt* restored=nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(lease->Database(),
        "SELECT is_spent,spent_txid,spent_height FROM utxos WHERE txid=? AND vout=0",
        -1,&restored,nullptr),SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(restored,1,spent_txid.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
    ASSERT_EQ(sqlite3_step(restored),SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(restored,0),1);
    EXPECT_EQ(reinterpret_cast<const char*>(sqlite3_column_text(restored,1)),spender);
    EXPECT_EQ(sqlite3_column_int(restored,2),102);
    sqlite3_finalize(restored);
    lease.reset();
    EXPECT_NEAR(use->Wallet().getBalance().total,
        historical_total-0.006+double(mined_amount)/100000000.0,0.00000001);
    index.reset();use.reset();
    error.clear();
    EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_NEAR(use->Wallet().getBalance().total,
        historical_total-0.006+double(mined_amount)/100000000.0,0.00000001);
}

// Older wallets can retain a proved spent coin while lacking its historical
// transaction row. The full-archive v3 source has the signed block body and
// all of its owned inputs; restore the on-chain net effect without claiming a
// recipient, fee or original local payment intent. A forged coin still fails.
TEST(WalletV3RecoveryRoute, MissingProvedHistoricalSpendRecoversWithoutInventingLocalIntent) {
    CanonicalRecoveryFixture f(false,true,true);
    const auto [historical_amount,historical_total]=f.PrepareFundedHistoricalWallet();
    ASSERT_EQ(f.f.blocks.at(101).vtx.size(),3u);
    const auto retained_id=f.f.blocks.at(101).vtx.at(1).GetTxid().AsUint256().GetHex();
    const auto spend_id=f.f.blocks.at(101).vtx.at(2).GetTxid().AsUint256().GetHex();
    double original_net=0;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        sqlite3_stmt* original=nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(lease->Database(),
            "SELECT amount,category FROM transactions WHERE txid=?",-1,&original,nullptr),SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_text(original,1,spend_id.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
        ASSERT_EQ(sqlite3_step(original),SQLITE_ROW);
        original_net=sqlite3_column_double(original,0);
        EXPECT_LT(original_net,0.0);
        EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(original,1)),"send");
        sqlite3_finalize(original);
        sqlite3_stmt* keep=nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(lease->Database(),
            "UPDATE transactions SET label='legacy-kept' WHERE txid=?",-1,&keep,nullptr),SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_text(keep,1,retained_id.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
        ASSERT_EQ(sqlite3_step(keep),SQLITE_DONE);
        EXPECT_EQ(sqlite3_changes(lease->Database()),1);
        sqlite3_finalize(keep);
        sqlite3_stmt* remove=nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(lease->Database(),
            "DELETE FROM transactions WHERE txid=?",-1,&remove,nullptr),SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_text(remove,1,spend_id.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
        ASSERT_EQ(sqlite3_step(remove),SQLITE_DONE);
        EXPECT_EQ(sqlite3_changes(lease->Database()),1);
        sqlite3_finalize(remove);
    }
    f.DowngradeToPreIdentityTransparentWallet();
    const auto mined_amount=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);

    const auto index_path=f.f.path/"v3-missing-historical-spend-index";
    {UTXOIndex v2(index_path.string());ASSERT_TRUE(v2.Initialize());}
    (void)UpgradeFullArchiveWalletIndexSchemaToV3(index_path);
    auto metadata=std::make_unique<UTXOIndex>(index_path.string());
    ASSERT_TRUE(metadata->InitializeFullArchiveV3MetadataOnly());
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().setUTXOIndex(nullptr);
        use->Wallet().DisableLegacyRescansForFullArchiveV3();
    }
    struct RestoreIndex {
        ChainstateService& source;
        std::unique_ptr<UTXOIndex> original;
        ~RestoreIndex() {
            auto replacement=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
                source,std::move(original));
            (void)replacement;
        }
    } restore{*f.f.service,ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(
        *f.f.service,std::move(metadata))};

    // This is a signed same-block child of an owned H101 output, not the
    // post-origin H102 shield spend already handled by the old recovery path.
    // Require the selected checked source to contain that input and the v3
    // origin to be H101 before asserting the old path's RED refusal.
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        uint64_t session=0;
        {
            auto lease=use->Wallet().AcquireDatabaseLease();
            session=lease->Session();
            ASSERT_FALSE(lease->BeginLegacyTransparentMigrationV3(index->Index(),session).empty());
        }
        const auto captured=f.f.service->getRuntimeWalletCoverageV3(
            use->Wallet(),session,index->Index());
        ASSERT_TRUE(captured.ok()) << static_cast<int>(captured.status());
        EXPECT_EQ((*captured)->Origin().OriginHeight(),101u);
        const auto id=TxId(uint256::FromHexUnsafe(spend_id));
        const auto selected=(*captured)->Transactions().find(id);
        ASSERT_NE(selected,(*captured)->Transactions().end());
        EXPECT_EQ(selected->second.height,101u);
        const auto parent=TxOutPoint{f.f.blocks.at(101).vtx.at(1).GetTxid(),0};
        EXPECT_TRUE(std::find(selected->second.inputs.begin(),selected->second.inputs.end(),parent)
            != selected->second.inputs.end());
        EXPECT_TRUE((*captured)->ObservedCoins().contains(parent));
    }

    // A row whose amount disagrees with the authenticated historical body is
    // still refused, even though the missing transaction could be rebuilt.
    const auto change_id=spend_id;
    const auto set_change_amount=[&](int64_t amount) {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        sqlite3_stmt* row=nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(lease->Database(),
            "UPDATE utxos SET amount=? WHERE txid=? AND vout=0",-1,&row,nullptr),SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_int64(row,1,amount),SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_text(row,2,change_id.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
        ASSERT_EQ(sqlite3_step(row),SQLITE_DONE);
        EXPECT_EQ(sqlite3_changes(lease->Database()),1);
        sqlite3_finalize(row);
    };
    set_change_amount(int64_t(historical_amount)+1);
    std::string error;
    EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::Deferred);
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->LegacyTransparentState(),
            WalletManager::LegacyTransparentState::Pending);
    }
    set_change_amount(int64_t(historical_amount));
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;

    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto lease=use->Wallet().AcquireDatabaseLease();
    EXPECT_EQ(lease->LegacyTransparentState(),WalletManager::LegacyTransparentState::Complete);
    sqlite3_stmt* spend=nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(lease->Database(),
        "SELECT category,label,amount,height,is_coinbase FROM transactions WHERE txid=?",
        -1,&spend,nullptr),SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(spend,1,spend_id.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
    ASSERT_EQ(sqlite3_step(spend),SQLITE_ROW);
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(spend,0)),"send");
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(spend,1)),"Recovered on-chain spend");
    EXPECT_NEAR(sqlite3_column_double(spend,2),original_net,0.00000001);
    EXPECT_EQ(sqlite3_column_int(spend,3),101);
    EXPECT_EQ(sqlite3_column_int(spend,4),0);
    EXPECT_EQ(sqlite3_step(spend),SQLITE_DONE);
    sqlite3_finalize(spend);
    sqlite3_stmt* retained=nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(lease->Database(),
        "SELECT label FROM transactions WHERE txid=?",-1,&retained,nullptr),SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(retained,1,retained_id.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
    ASSERT_EQ(sqlite3_step(retained),SQLITE_ROW);
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(retained,0)),"legacy-kept");
    sqlite3_finalize(retained);
    lease.reset();
    EXPECT_NEAR(use->Wallet().getBalance().total,
        historical_total+double(mined_amount)/100000000.0,0.00000001);
}

namespace {
void LegacyWalletSql(CanonicalRecoveryFixture& f,const std::string& sql) {
    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto lease=use->Wallet().AcquireDatabaseLease();
    char* message=nullptr;
    const int rc=sqlite3_exec(lease->Database(),sql.c_str(),nullptr,nullptr,&message);
    const std::string error=message?message:"";sqlite3_free(message);
    OrchardAdmissionFixture::Require(rc==SQLITE_OK);
    OrchardAdmissionFixture::Require(error.empty());
}
// Copies an owned script and address from a real row, so only the outpoint
// (or height) differs from what the chain proves.
std::string ForgedLegacyCoin(const std::string& txid,int height) {
    return "INSERT INTO utxos(wallet_id,txid,vout,address,amount,script_pubkey,height,is_coinbase,is_spent) "
        "SELECT wallet_id,'"+txid+"',0,address,amount,script_pubkey,"+std::to_string(height)+",0,0 "
        "FROM utxos ORDER BY id LIMIT 1";
}
din::Json LegacyBalanceReply(CanonicalRecoveryFixture& f) {
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    return rpc_context_wallet_getbalance(request,din::obj());
}
din::Json LegacyWalletInfoReply(CanonicalRecoveryFixture& f) {
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    return rpc_context_wallet_getwalletinfo(request,din::obj());
}
WalletManager::LegacyTransparentState LegacyStateOf(CanonicalRecoveryFixture& f) {
    auto use=WalletService::AcquireWalletUse(f.wallet);
    return use->Wallet().AcquireDatabaseLease()->LegacyTransparentState();
}
} // namespace

// The chain wins: a copied legacy wallet's rows this chain does not contain
// (a coin, a history entry, a recorded spend) are set aside once the node
// knows it is at the tip, and setup completes with the chain's balance. The
// removed rows are written first to a file next to the wallet. Until the tip
// is known nothing is removed and the answer is the retryable catch-up.
TEST(WalletV3RecoveryRoute, HistoryNotOnChainIsSetAsideAtAKnownTip) {
    CanonicalRecoveryFixture f(false,true);
    const auto [historical_amount,historical_total]=f.PrepareFundedHistoricalWallet();
    (void)historical_amount;
    f.DowngradeToPreIdentityTransparentWallet();
    const auto mined=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    NativeV3IndexScope scope(f,"v3-history-not-on-chain-index");
    const std::string coin(64,'e'),history(64,'d'),spender(64,'f');
    LegacyWalletSql(f,ForgedLegacyCoin(coin,101));
    LegacyWalletSql(f,"INSERT INTO transactions(wallet_id,txid,address,amount,category,height) "
        "SELECT wallet_id,'"+history+"',address,0.04,'receive',101 FROM utxos ORDER BY id LIMIT 1");
    LegacyWalletSql(f,"UPDATE utxos SET is_spent=1,spent_txid='"+spender+"',spent_height=101 "
        "WHERE id=(SELECT id FROM utxos WHERE is_spent=0 AND height>0 AND txid<>'"+coin+"' ORDER BY id LIMIT 1)");
    const auto rows=[&](const std::string& sql) {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        return NativeTestCount(use->Wallet(),sql);
    };
    const auto local_rows=[&] {
        return rows("SELECT count(*) FROM utxos WHERE txid='"+coin+"'")+
            rows("SELECT count(*) FROM transactions WHERE txid='"+history+"'")+
            rows("SELECT count(*) FROM utxos WHERE spent_txid='"+spender+"'");
    };
    ASSERT_EQ(local_rows(),3);
    std::string wallet_file;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        wallet_file=sqlite3_db_filename(use->Wallet().AcquireDatabaseLease()->Database(),"main");
    }
    const auto set_aside_files=[&] {
        std::vector<std::filesystem::path> found;
        const auto wallet_path=std::filesystem::path(wallet_file);
        for(const auto& entry:std::filesystem::directory_iterator(wallet_path.parent_path()))
            if(entry.path().filename().string().rfind(wallet_path.filename().string()+".recovery-set-aside-",0)==0)
                found.push_back(entry.path());
        return found;
    };

    std::string error;
    // No peer height: not known to be at the tip.
    EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::Deferred);
    const auto waiting=LegacyBalanceReply(f);
    EXPECT_EQ(waiting["error_code"].asString(),"wallet_balance_not_current") << waiting.toStyledString();
    EXPECT_TRUE(waiting["retryable"].asBool());
    EXPECT_EQ(local_rows(),3);
    EXPECT_TRUE(set_aside_files().empty());
    EXPECT_FALSE(LegacyWalletInfoReply(f).isMember("recovery_set_aside"));

    f.f.service->SetBestHeaderHeightForTest(102);
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    EXPECT_EQ(LegacyStateOf(f),WalletManager::LegacyTransparentState::Complete);
    const auto balance=LegacyBalanceReply(f);
    EXPECT_FALSE(balance.isMember("error_code")) << balance.toStyledString();
    EXPECT_EQ(local_rows(),0);
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_NEAR(use->Wallet().getBalance().total,
            historical_total+double(mined)/100000000.0,0.00000001);
    }
    const auto files=set_aside_files();
    ASSERT_EQ(files.size(),1u);
    std::ifstream in(files.front());std::stringstream text;text<<in.rdbuf();
    const auto body=text.str();
    EXPECT_NE(body.find("\"kind\":\"header\""),std::string::npos) << body;
    EXPECT_NE(body.find("\"tip_height\":102"),std::string::npos) << body;
    EXPECT_NE(body.find("\"txid\":\""+coin+"\""),std::string::npos) << body;
    EXPECT_NE(body.find("\"txid\":\""+history+"\""),std::string::npos) << body;
    EXPECT_NE(body.find("\"spent_txid\":\""+spender+"\""),std::string::npos) << body;
    EXPECT_NE(body.find("\"reason\":\"not on this chain\""),std::string::npos) << body;
    EXPECT_NE(body.find("\"reason\":\"recorded spend not on this chain\""),std::string::npos) << body;
    EXPECT_EQ(std::count(body.begin(),body.end(),'\n'),4) << body;
    // Owner policy: a complete copy of the wallet from before the removal.
    const auto backup=wallet_file+".backup-before-set-aside-"+
        f.f.service->GetActiveTip()->hash.GetHex().substr(0,16)+".sqlite";
    EXPECT_NE(body.find("\"backup\":\""+std::filesystem::path(backup).filename().string()+"\""),std::string::npos) << body;
    sqlite3* copy=nullptr;
    ASSERT_EQ(sqlite3_open_v2(backup.c_str(),&copy,SQLITE_OPEN_READONLY,nullptr),SQLITE_OK) << backup;
    sqlite3_stmt* held=nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(copy,("SELECT (SELECT count(*) FROM utxos WHERE txid='"+coin+"')+"
        "(SELECT count(*) FROM transactions WHERE txid='"+history+"')+"
        "(SELECT count(*) FROM utxos WHERE spent_txid='"+spender+"')").c_str(),-1,&held,nullptr),SQLITE_OK);
    ASSERT_EQ(sqlite3_step(held),SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(held,0),3) << "the backup holds the wallet as it was before the removal";
    sqlite3_finalize(held);sqlite3_close(copy);
    // The notice the app shows once: counts and file names only.
    const auto notice=LegacyWalletInfoReply(f)["recovery_set_aside"];
    EXPECT_EQ(notice["count"].asUInt(),3u) << notice.toStyledString();
    EXPECT_EQ(notice["payments"].asUInt(),0u);
    EXPECT_EQ(notice["file"].asString(),files.front().filename().string());
    EXPECT_EQ(notice["backup"].asString(),std::filesystem::path(backup).filename().string());
    EXPECT_EQ(notice["tip_height"].asUInt(),102u);
    EXPECT_FALSE(LegacyBalanceReply(f).isMember("recovery_set_aside")) << "not on the balance hot path";
    // A damaged stored notice is display only: wallet info still answers.
    LegacyWalletSql(f,"UPDATE wallet_meta SET recovery_set_aside_notice='{not json' WHERE id=1");
    const auto damaged=LegacyWalletInfoReply(f);
    EXPECT_FALSE(damaged.isMember("recovery_set_aside")) << damaged.toStyledString();
    EXPECT_FALSE(damaged.isMember("error_code")) << damaged.toStyledString();
    EXPECT_EQ(damaged["walletname"].asString(),"canonical-recovery");
}

// "The chain does not contain it" holds only on a node that has the chain
// from the first block. A folder started from a snapshot (assumed or
// promoted base) must never reach the set-aside: rows stay, no file. The
// full-archive snapshot checks sit in three places on this path (the
// reconcile entry and twice in getRuntimeWalletCoverageV3); this fails only
// with all three removed.
TEST(WalletV3RecoveryRoute, SnapshotStartedFolderNeverSetsRowsAside) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    NativeV3IndexScope scope(f,"v3-snapshot-no-set-aside-index");
    const std::string coin(64,'e'),send(64,'c');
    LegacyWalletSql(f,ForgedLegacyCoin(coin,50));
    LegacyWalletSql(f,"INSERT INTO transactions(wallet_id,txid,address,amount,category,height) "
        "SELECT wallet_id,'"+send+"',address,-0.01,'send',0 FROM utxos ORDER BY id LIMIT 1");
    const auto rows=[&] {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        return NativeTestCount(use->Wallet(),"SELECT count(*) FROM utxos WHERE txid='"+coin+"'")+
            NativeTestCount(use->Wallet(),"SELECT count(*) FROM transactions WHERE txid='"+send+"'");
    };
    std::string wallet_file;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        wallet_file=sqlite3_db_filename(use->Wallet().AcquireDatabaseLease()->Database(),"main");
    }
    const auto files=[&] {
        size_t found=0;
        for(const auto& entry:std::filesystem::directory_iterator(std::filesystem::path(wallet_file).parent_path()))
            if(entry.path().string().rfind(wallet_file+".",0)==0&&
               entry.path().string().find("set-aside")!=std::string::npos)++found;
        return found;
    };
    const auto base=f.f.service->GetActiveTip()->pprev->hash;
    f.f.service->SetBestHeaderHeightForTest(102);
    for(const bool promoted:{false,true}) {
        ShieldedStateStartupTestAccess::CacheSnapshotBase(*f.f.service,base,101,promoted);
        std::string error;
        EXPECT_NE(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << (promoted?"promoted":"assumed");
        EXPECT_NE(LegacyStateOf(f),WalletManager::LegacyTransparentState::Complete);
        EXPECT_EQ(rows(),2) << (promoted?"promoted":"assumed");
        EXPECT_EQ(files(),0u) << (promoted?"promoted":"assumed");
    }
    // Positive control: the same wallet and rows with the snapshot base
    // cleared are set aside, so the snapshot state is the difference.
    ShieldedStateStartupTestAccess::CacheSnapshotBase(*f.f.service,uint256{},0,true);
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    EXPECT_EQ(rows(),0);
    EXPECT_EQ(files(),2u) << "set-aside file and backup";
}

// The set-aside file never replaces an existing file, and a retry after a
// failed commit reuses the file (and the backup) it already wrote instead of
// writing a second copy.
TEST(WalletV3RecoveryRoute, SetAsideFileIsNeverOverwrittenAndARetryReusesIt) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    NativeV3IndexScope scope(f,"v3-set-aside-reuse-index");
    const std::string history(64,'d');
    LegacyWalletSql(f,"INSERT INTO transactions(wallet_id,txid,address,amount,category,height) "
        "SELECT wallet_id,'"+history+"',address,0.04,'receive',101 FROM utxos ORDER BY id LIMIT 1");
    std::string wallet_file;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        wallet_file=sqlite3_db_filename(use->Wallet().AcquireDatabaseLease()->Database(),"main");
    }
    const auto prefix=wallet_file+".recovery-set-aside-"+f.f.service->GetActiveTip()->hash.GetHex().substr(0,16);
    // Something already holds the first name: it must stay as it is.
    { std::ofstream other(prefix+".jsonl",std::ios::binary);other<<"not ours\n"; }
    // The first attempt writes its file, then its commit fails.
    LegacyWalletSql(f,"CREATE TEMP TRIGGER block_removal BEFORE DELETE ON transactions "
        "BEGIN SELECT RAISE(ABORT,'test: commit fails'); END");
    f.f.service->SetBestHeaderHeightForTest(102);
    std::string error;
    EXPECT_NE(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix);
    EXPECT_EQ(LegacyStateOf(f),WalletManager::LegacyTransparentState::Pending);
    LegacyWalletSql(f,"DROP TRIGGER temp.block_removal");
    const auto files=[&] {
        std::vector<std::string> found;
        const auto dir=std::filesystem::path(wallet_file).parent_path();
        for(const auto& entry:std::filesystem::directory_iterator(dir)) {
            const auto name=entry.path().string();
            if(name.rfind(wallet_file+".recovery-set-aside-",0)==0||name.rfind(wallet_file+".backup-before-set-aside-",0)==0)
                found.push_back(entry.path().filename().string());
        }
        std::sort(found.begin(),found.end());
        return found;
    };
    const auto after_failure=files();
    ASSERT_EQ(after_failure.size(),3u) << "backup, the other file, and -2";
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    EXPECT_EQ(files(),after_failure) << "the retry reuses its file and backup";
    std::ifstream other(prefix+".jsonl",std::ios::binary);std::stringstream text;text<<other.rdbuf();
    EXPECT_EQ(text.str(),"not ours\n");
    std::ifstream ours(prefix+"-2.jsonl",std::ios::binary);std::stringstream rows;rows<<ours.rdbuf();
    EXPECT_NE(rows.str().find("\"txid\":\""+history+"\""),std::string::npos) << rows.str();
}

// A history row the chain contains, but recorded differently (here as a
// coinbase, which it is not): it is removed, set aside, and re-created from
// the chain in the same commit.
TEST(WalletV3RecoveryRoute, HistoryRecordedDifferentlyIsRecreatedFromTheChain) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    NativeV3IndexScope scope(f,"v3-history-recorded-differently-index");
    const auto rows=[&](const std::string& sql) {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        return NativeTestCount(use->Wallet(),sql);
    };
    const auto funded=f.f.blocks.at(101).vtx.at(1).GetTxid().AsUint256().GetHex();
    LegacyWalletSql(f,"DELETE FROM transactions WHERE txid='"+funded+"'");
    LegacyWalletSql(f,"INSERT INTO transactions(wallet_id,txid,address,amount,category,height,is_coinbase) "
        "SELECT wallet_id,'"+funded+"',address,1.0,'generate',101,1 FROM utxos ORDER BY id LIMIT 1");
    f.f.service->SetBestHeaderHeightForTest(102);
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    EXPECT_EQ(rows("SELECT count(*) FROM transactions WHERE txid='"+funded+"'"),1);
    EXPECT_EQ(rows("SELECT count(*) FROM transactions WHERE txid='"+funded+"' AND is_coinbase=0 AND height=101"),1);
}

// Rows above the tip that was checked are "not synced yet", never "not on this
// chain": a recovery folder still syncing must keep the retryable answer.
TEST(WalletV3RecoveryRoute, LegacyRowsAboveTheCheckedTipKeepCatchingUp) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    NativeV3IndexScope scope(f,"v3-rows-above-tip-index");
    // At a known tip, so only "above the checked tip" can make it wait.
    f.f.service->SetBestHeaderHeightForTest(102);
    const auto expect_catching_up=[&](const char* phase) {
        std::string error;
        EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::Deferred) << phase;
        EXPECT_EQ(LegacyStateOf(f),WalletManager::LegacyTransparentState::Pending) << phase;
        const auto reply=LegacyBalanceReply(f);
        EXPECT_EQ(reply["error_code"].asString(),"wallet_balance_not_current") << phase << "\n" << reply.toStyledString();
        EXPECT_TRUE(reply["retryable"].asBool()) << phase;
        EXPECT_EQ(reply["error"].asString(),"Legacy transparent wallet is catching up to the selected chain") << phase;
        EXPECT_EQ(reply["wait_reason"].asString(),"rows_above_tip") << phase;
    };
    // An unproved coin created above the tip, next to an unproved one below it.
    LegacyWalletSql(f,ForgedLegacyCoin(std::string(64,'e'),110));
    LegacyWalletSql(f,ForgedLegacyCoin(std::string(64,'d'),101));
    expect_catching_up("coin above the tip");
    {
        // Both apply (behind the headers too): the node is behind.
        f.f.service->SetBestHeaderHeightForTest(150);
        std::string error;
        EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::Deferred);
        EXPECT_EQ(LegacyBalanceReply(f)["wait_reason"].asString(),"node_behind");
        f.f.service->SetBestHeaderHeightForTest(102);
    }
    LegacyWalletSql(f,"DELETE FROM utxos WHERE txid IN ('"+std::string(64,'e')+"','"+std::string(64,'d')+"')");
    // A real coin recorded as spent above the tip.
    LegacyWalletSql(f,"UPDATE utxos SET is_spent=1,spent_txid='"+std::string(64,'f')+"',spent_height=110 "
        "WHERE id=(SELECT id FROM utxos WHERE is_spent=0 ORDER BY id LIMIT 1)");
    expect_catching_up("spend above the tip");
    LegacyWalletSql(f,"UPDATE utxos SET is_spent=0,spent_txid=NULL,spent_height=NULL WHERE spent_txid='"+std::string(64,'f')+"'");
    std::string error;
    EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
}

// Owner policy: a copied wallet's send that never confirmed is dropped as
// cancelled and the coins it spent count again, but only once the node knows
// it is at the tip. Behind its headers, or with no best header at all, the
// rows may still be in a later block: nothing is dropped and the answer stays
// the retryable catch-up. A never-mined shield goes the same way (the legacy
// note store counts neither its pending note nor a pending spend).
TEST(WalletV3RecoveryRoute, UnconfirmedLegacySendsAreCancelledOnlyAtAKnownTip) {
    CanonicalRecoveryFixture f(false,true);
    const auto [historical_amount,historical_total]=f.PrepareFundedHistoricalWallet();
    (void)historical_amount;
    f.DowngradeToPreIdentityTransparentWallet();
    const auto mined=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    NativeV3IndexScope scope(f,"v3-unconfirmed-sends-index");
    const std::string send(64,'c'),change(64,'b'),shield(64,'9'),receive(64,'8');
    LegacyWalletSql(f,"INSERT INTO transactions(wallet_id,txid,address,amount,category,height) "
        "SELECT wallet_id,'"+send+"',address,-0.01,'send',0 FROM utxos ORDER BY id LIMIT 1");
    LegacyWalletSql(f,ForgedLegacyCoin(change,0));
    // The real coin the never-mined send spent, recorded as spent by it.
    LegacyWalletSql(f,"UPDATE utxos SET is_spent=1,spent_txid='"+send+"',spent_height=0 "
        "WHERE id=(SELECT id FROM utxos WHERE is_spent=0 AND height>0 ORDER BY id LIMIT 1)");
    LegacyWalletSql(f,"INSERT INTO transactions(wallet_id,txid,address,amount,category,height) "
        "SELECT wallet_id,'"+shield+"',address,-0.02,'shield',0 FROM utxos ORDER BY id LIMIT 1");
    // An unconfirmed receive the chain does not contain goes the same way.
    LegacyWalletSql(f,"INSERT INTO transactions(wallet_id,txid,address,amount,category,height) "
        "SELECT wallet_id,'"+receive+"',address,0.03,'receive',0 FROM utxos ORDER BY id LIMIT 1");
    const auto rows=[&](const std::string& sql) {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        return NativeTestCount(use->Wallet(),sql);
    };
    const auto local_rows=[&] {
        return rows("SELECT count(*) FROM transactions WHERE txid='"+send+"'")+
            rows("SELECT count(*) FROM utxos WHERE txid='"+change+"'")+
            rows("SELECT count(*) FROM utxos WHERE spent_txid='"+send+"'")+
            rows("SELECT count(*) FROM transactions WHERE txid='"+receive+"'")+
            rows("SELECT count(*) FROM transactions WHERE txid='"+shield+"'");
    };
    ASSERT_EQ(local_rows(),5);
    std::string error;

    const auto expect_waiting=[&](const char* phase) {
        EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::Deferred) << phase;
        EXPECT_EQ(LegacyStateOf(f),WalletManager::LegacyTransparentState::Pending) << phase;
        const auto reply=LegacyBalanceReply(f);
        EXPECT_EQ(reply["error_code"].asString(),"wallet_balance_not_current") << phase << "\n" << reply.toStyledString();
        EXPECT_TRUE(reply["retryable"].asBool()) << phase;
        EXPECT_EQ(local_rows(),5) << phase << ": nothing is dropped before the tip is known";
    };
    f.f.service->SetBestHeaderHeightForTest(150);
    expect_waiting("behind the headers");
    // The node's own signals: no peer has reported a height yet (an offline
    // or just-restarted node), so the tip is not known even if the stored
    // headers end here.
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    expect_waiting("no peer height");

    // Known at the tip: the send is cancelled and the chain's coins count.
    f.f.service->SetBestHeaderHeightForTest(102);
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_EQ(LegacyStateOf(f),WalletManager::LegacyTransparentState::Complete);
    const auto balance=LegacyBalanceReply(f);
    EXPECT_FALSE(balance.isMember("error_code")) << balance.toStyledString();
    EXPECT_EQ(local_rows(),0);
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_NEAR(use->Wallet().getBalance().total,
        historical_total+double(mined)/100000000.0,0.00000001);
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
}

// Only a coin row, no history: an unconfirmed creation the chain does not
// contain is kept while the node is behind its headers (retryable), and set
// aside only once the tip is known.
TEST(WalletV3RecoveryRoute, UnconfirmedCoinWithoutHistoryIsKeptWhileBehind) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    NativeV3IndexScope scope(f,"v3-unconfirmed-coin-only-index");
    const std::string change(64,'b');
    LegacyWalletSql(f,ForgedLegacyCoin(change,0));
    const auto coin_rows=[&] {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        return NativeTestCount(use->Wallet(),"SELECT count(*) FROM utxos WHERE txid='"+change+"'");
    };
    f.f.service->SetBestHeaderHeightForTest(150);
    std::string error;
    EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::Deferred);
    const auto reply=LegacyBalanceReply(f);
    EXPECT_EQ(reply["error_code"].asString(),"wallet_balance_not_current") << reply.toStyledString();
    EXPECT_TRUE(reply["retryable"].asBool());
    EXPECT_EQ(coin_rows(),1) << "nothing is dropped behind the headers";
    EXPECT_EQ(reply["wait_reason"].asString(),"node_behind") << reply.toStyledString();
    f.f.service->SetBestHeaderHeightForTest(102);
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    EXPECT_EQ(coin_rows(),0);
}

// The node's own signals, without the test override: a peer reporting a
// height above the tip keeps the wallet waiting; once peers report nothing
// higher than the tip (and the stored best header ends there) the rows are
// dropped. Proves the production gate opens at all.
TEST(WalletV3RecoveryRoute, RealSyncSignalsPeerAboveTheTipKeepsWaiting) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    NativeV3IndexScope scope(f,"v3-real-sync-signals-index");
    const std::string send(64,'c');
    LegacyWalletSql(f,"INSERT INTO transactions(wallet_id,txid,address,amount,category,height) "
        "SELECT wallet_id,'"+send+"',address,-0.01,'send',0 FROM utxos ORDER BY id LIMIT 1");
    const auto rows=[&] {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        return NativeTestCount(use->Wallet(),"SELECT count(*) FROM transactions WHERE txid='"+send+"'");
    };
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    const auto snapshot=f.f.service->GetSyncSnapshot();
    ASSERT_TRUE(snapshot.has_best_header) << "fixture must have a real best header";
    ASSERT_LE(snapshot.best_header_height,102u);
    std::string error;
    f.f.service->UpdateNetworkHeight(150);
    EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::Deferred);
    EXPECT_TRUE(LegacyBalanceReply(f)["retryable"].asBool());
    EXPECT_EQ(rows(),1) << "a peer above the tip keeps the wallet waiting";
}
// Reported heights count until the headers are known, and never after that.
TEST(WalletV3RecoveryRoute, NetworkHeightFollowsTheHeadersOnceTheyAreKnown) {
    CanonicalRecoveryFixture f(false,true);
    auto& chain=*f.f.service;
    const auto tip=chain.GetActiveTip()->height;
    const auto headers=chain.GetSyncSnapshot();
    ASSERT_TRUE(headers.has_best_header);
    ASSERT_EQ(headers.best_header_height,tip);
    chain.UpdateNetworkHeight(tip);
    EXPECT_FALSE(chain.NetworkHeadersKnown());
    chain.NoteHeadersComplete();
    EXPECT_TRUE(chain.NetworkHeadersKnown());
    // The peer that had no more headers can be behind. Another one reports more.
    chain.UpdateNetworkHeight(tip+48);
    EXPECT_FALSE(chain.NetworkHeadersKnown());
    EXPECT_TRUE(chain.IsInIBD());
    EXPECT_EQ(chain.GetIBDProgress().network_height,tip+48);
    // It had a minute to show them.
    chain.NoteHeadersComplete(std::chrono::steady_clock::now()-std::chrono::seconds(61));
    chain.NoteHeadersComplete(); // Only the first time counts.
    for(const uint32_t reported:{tip+48,tip+5000}) {
        chain.UpdateNetworkHeight(reported);
        EXPECT_TRUE(chain.NetworkHeadersKnown());
        EXPECT_FALSE(chain.IsInIBD());
        EXPECT_EQ(chain.GetNetworkHeight(),tip);
        EXPECT_EQ(chain.GetIBDProgress().network_height,tip);
    }
}
TEST(WalletV3RecoveryRoute, RealSyncSignalsAtTheTipCancel) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    NativeV3IndexScope scope(f,"v3-real-sync-signals-tip-index");
    const std::string send(64,'c');
    LegacyWalletSql(f,"INSERT INTO transactions(wallet_id,txid,address,amount,category,height) "
        "SELECT wallet_id,'"+send+"',address,-0.01,'send',0 FROM utxos ORDER BY id LIMIT 1");
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    ASSERT_TRUE(f.f.service->GetSyncSnapshot().has_best_header);
    f.f.service->UpdateNetworkHeight(102);
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_EQ(NativeTestCount(use->Wallet(),"SELECT count(*) FROM transactions WHERE txid='"+send+"'"),0);
}

// A payment the wallet prepared itself and that never mined: behind the
// headers it waits; at a known tip it is set aside (written to the file), its
// coin counts again, and nothing reserves it any more.
TEST(WalletV3RecoveryRoute, PreparedPaymentIsSetAsideAtAKnownTip) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    (void)f.MineToWallet();
    NativeV3IndexScope scope(f,"v3-prepared-payment-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    double before=0;
    {auto use=WalletService::AcquireWalletUse(f.wallet);before=use->Wallet().getBalance().total;}
    f.context.tx_ingress=f.f.ingress.get();
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    din::Json payment=din::obj();
    payment["address"]=OrchardMiningPayout;payment["amount_una"]=Json::UInt64(100000);payment["fee_rate"]=1;
    const auto sent=rpc_context_wallet_sendtoaddress(request,payment);
    f.context.tx_ingress=nullptr;
    std::string txid;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        const auto payments=use->Wallet().getPendingPayments();
        ASSERT_EQ(payments.size(),1u) << sent.toStyledString();
        txid=payments.front().txid;
    }
    // As if copied before it mined: the wallet goes through recovery again.
    LegacyWalletSql(f,"UPDATE wallet_meta SET runtime_legacy_transparent_state_v1='pending' WHERE id=1");
    f.f.service->SetBestHeaderHeightForTest(150);
    EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::Deferred);
    EXPECT_TRUE(LegacyBalanceReply(f)["retryable"].asBool());
    EXPECT_EQ(WalletService::AcquireWalletUse(f.wallet)->Wallet().getPendingPayments().size(),1u)
        << "behind the headers the payment waits";
    f.f.service->SetBestHeaderHeightForTest(f.f.service->GetActiveTip()->height);
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_TRUE(use->Wallet().getPendingPayments().empty());
    EXPECT_NEAR(use->Wallet().getBalance().total,before,0.00000001) << "the prepared payment's coin counts again";
    EXPECT_EQ(NativeTestCount(use->Wallet(),"SELECT count(*) FROM transactions WHERE txid='"+txid+"'"),0);
    std::string wallet_file=sqlite3_db_filename(use->Wallet().AcquireDatabaseLease()->Database(),"main");
    bool recorded=false;
    for(const auto& entry:std::filesystem::directory_iterator(std::filesystem::path(wallet_file).parent_path())) {
        if(entry.path().string().find(".recovery-set-aside-")==std::string::npos)continue;
        std::ifstream in(entry.path());std::stringstream text;text<<in.rdbuf();
        recorded|=text.str().find("\"kind\":\"payment\",\"reason\":\"prepared payment never confirmed\",\"txid\":\""+txid+"\"")!=std::string::npos;
    }
    EXPECT_TRUE(recorded) << "the payment is written to the set-aside file";
    EXPECT_EQ(LegacyWalletInfoReply(f)["recovery_set_aside"]["payments"].asUInt(),1u);
}

// The audit case: the wallet was copied minutes after a send, which then
// confirmed. Its rows still say height 0; the chain contains the send, so the
// reconcile records it at its height, even while the node is behind.
TEST(WalletV3RecoveryRoute, SendConfirmedAfterTheCopyIsRecordedAtItsHeight) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    const auto receiver=orchard::WalletKeys::FromSeed(std::array<uint8_t,64>{53},0);
    const auto shield=f.ShieldHistoricalWalletCoin(receiver);
    const auto spender=shield.GetTxid().AsUint256().GetHex();
    (void)f.Mine(shield);
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
    const auto spent_txid=f.f.blocks.at(101).vtx.at(1).GetTxid().AsUint256().GetHex();
    NativeV3IndexScope scope(f,"v3-confirmed-after-copy-index");
    const auto rows=[&](const std::string& sql) {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        return NativeTestCount(use->Wallet(),sql);
    };
    // As written before the send confirmed: history, spent input and change
    // all at height 0.
    LegacyWalletSql(f,"DELETE FROM transactions WHERE txid='"+spender+"'");
    LegacyWalletSql(f,"INSERT INTO transactions(wallet_id,txid,address,amount,category,height) "
        "SELECT wallet_id,'"+spender+"',address,-0.006,'send',0 FROM utxos ORDER BY id LIMIT 1");
    LegacyWalletSql(f,"UPDATE utxos SET is_spent=1,spent_txid='"+spender+"',spent_height=0 "
        "WHERE txid='"+spent_txid+"' AND vout=0");
    // Its change (fee 100000 and deposit 500000 una, as ShieldHistoricalWalletCoin builds it).
    LegacyWalletSql(f,"INSERT INTO utxos(wallet_id,txid,vout,address,amount,script_pubkey,height,is_coinbase,is_spent) "
        "SELECT wallet_id,'"+spender+"',0,address,amount-600000,script_pubkey,0,0,0 "
        "FROM utxos WHERE txid='"+spent_txid+"' AND vout=0");
    ASSERT_EQ(rows("SELECT count(*) FROM utxos WHERE txid='"+spender+"' AND height=0"),1);
    f.f.service->SetBestHeaderHeightForTest(150);
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    EXPECT_EQ(LegacyStateOf(f),WalletManager::LegacyTransparentState::Complete);
    const auto balance=LegacyBalanceReply(f);
    EXPECT_FALSE(balance.isMember("error_code")) << balance.toStyledString();
    EXPECT_EQ(rows("SELECT count(*) FROM transactions WHERE txid='"+spender+"' AND height=102"),1);
    EXPECT_EQ(rows("SELECT count(*) FROM utxos WHERE txid='"+spent_txid+"' AND vout=0 AND is_spent=1 "
        "AND spent_txid='"+spender+"' AND spent_height=102"),1);
    EXPECT_EQ(rows("SELECT count(*) FROM utxos WHERE txid='"+spender+"' AND height=102"),1);
}

// A copied wallet's send that never mined, whose input the chain shows spent
// by a different, mined transaction: the send is cancelled, but the coin
// must not come back spendable; it takes the chain's spend.
TEST(WalletV3RecoveryRoute, CancelledSendsInputSpentElsewhereStaysSpent) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    const auto receiver=orchard::WalletKeys::FromSeed(std::array<uint8_t,64>{53},0);
    const auto shield=f.ShieldHistoricalWalletCoin(receiver);
    const auto mined_spender=shield.GetTxid().AsUint256().GetHex();
    (void)f.Mine(shield);
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
    const auto spent_txid=f.f.blocks.at(101).vtx.at(1).GetTxid().AsUint256().GetHex();
    NativeV3IndexScope scope(f,"v3-cancelled-send-input-spent-index");
    const std::string never_mined(64,'c');
    LegacyWalletSql(f,"DELETE FROM transactions WHERE txid='"+mined_spender+"'");
    LegacyWalletSql(f,"INSERT INTO transactions(wallet_id,txid,address,amount,category,height) "
        "SELECT wallet_id,'"+never_mined+"',address,-0.01,'send',0 FROM utxos ORDER BY id LIMIT 1");
    LegacyWalletSql(f,"UPDATE utxos SET is_spent=1,spent_txid='"+never_mined+"',spent_height=0 "
        "WHERE txid='"+spent_txid+"' AND vout=0");
    f.f.service->SetBestHeaderHeightForTest(103);
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    EXPECT_EQ(LegacyStateOf(f),WalletManager::LegacyTransparentState::Complete);
    const auto rows=[&](const std::string& sql) {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        return NativeTestCount(use->Wallet(),sql);
    };
    EXPECT_EQ(rows("SELECT count(*) FROM transactions WHERE txid='"+never_mined+"'"),0);
    EXPECT_EQ(rows("SELECT count(*) FROM utxos WHERE txid='"+spent_txid+"' AND vout=0 AND is_spent=1 "
        "AND spent_txid='"+mined_spender+"' AND spent_height=102"),1);
    EXPECT_EQ(rows("SELECT count(*) FROM utxos WHERE txid='"+spent_txid+"' AND vout=0 AND is_spent=0"),0);
}

// A height-0 row, unspent in the wallet, for a coin the chain shows created
// and then spent since the copy: the chain proves it, so it is updated in
// place (local columns kept), never "cancelled" and re-inserted, and it does
// not wait for the headers.
TEST(WalletV3RecoveryRoute, HeightZeroCoinCreatedAndSpentOnChainIsProvedInPlace) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    const auto receiver=orchard::WalletKeys::FromSeed(std::array<uint8_t,64>{53},0);
    const auto shield=f.ShieldHistoricalWalletCoin(receiver);
    const auto spender=shield.GetTxid().AsUint256().GetHex();
    (void)f.Mine(shield);
    (void)f.MineToWallet();
    const auto coin_txid=f.f.blocks.at(101).vtx.at(1).GetTxid().AsUint256().GetHex();
    NativeV3IndexScope scope(f,"v3-height-zero-proved-index");
    LegacyWalletSql(f,"UPDATE utxos SET height=0,is_spent=0,spent_txid=NULL,spent_height=NULL,"
        "address=address WHERE txid='"+coin_txid+"' AND vout=0");
    const auto rows=[&](const std::string& sql) {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        return NativeTestCount(use->Wallet(),sql);
    };
    const int id=rows("SELECT id FROM utxos WHERE txid='"+coin_txid+"' AND vout=0");
    f.f.service->SetBestHeaderHeightForTest(150);
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    EXPECT_EQ(rows("SELECT count(*) FROM utxos WHERE id="+std::to_string(id)+" AND txid='"+coin_txid+
        "' AND height=101 AND is_spent=1 AND spent_txid='"+spender+"' AND spent_height=102"),1);
}

namespace {
// A copied wallet holds a send that had not mined: it is cancelled at a known
// tip. The same signed send then mines. The wallet must follow the chain:
// the restored coin spent, any change credited, no stuck state.
void CancelledSendThatMinesLaterIsFollowed(bool transparent_change) {
    CanonicalRecoveryFixture f(false,true);
    const auto [historical_amount,historical_total]=f.PrepareFundedHistoricalWallet();
    (void)historical_amount;
    f.DowngradeToPreIdentityTransparentWallet();
    const auto first_mined=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    const auto receiver=orchard::WalletKeys::FromSeed(std::array<uint8_t,64>{53},0);
    const auto send=f.ShieldHistoricalWalletCoin(receiver,transparent_change);
    const auto spender=send.GetTxid().AsUint256().GetHex();
    const auto coin_txid=f.f.blocks.at(101).vtx.at(1).GetTxid().AsUint256().GetHex();
    NativeV3IndexScope scope(f,transparent_change?"v3-cancel-then-mine-index":"v3-cancel-then-mine-nochange-index");
    const auto rows=[&](const std::string& sql) {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        return NativeTestCount(use->Wallet(),sql);
    };
    const int64_t coin_amount=rows("SELECT amount FROM utxos WHERE txid='"+coin_txid+"' AND vout=0");
    ASSERT_GT(coin_amount,600000);
    LegacyWalletSql(f,"INSERT INTO transactions(wallet_id,txid,address,amount,category,height) "
        "SELECT wallet_id,'"+spender+"',address,-0.006,'send',0 FROM utxos ORDER BY id LIMIT 1");
    LegacyWalletSql(f,"UPDATE utxos SET is_spent=1,spent_txid='"+spender+"',spent_height=0 "
        "WHERE txid='"+coin_txid+"' AND vout=0");
    if(transparent_change)
        LegacyWalletSql(f,"INSERT INTO utxos(wallet_id,txid,vout,address,amount,script_pubkey,height,is_coinbase,is_spent) "
            "SELECT wallet_id,'"+spender+"',0,address,amount-600000,script_pubkey,0,0,0 "
            "FROM utxos WHERE txid='"+coin_txid+"' AND vout=0");
    f.f.service->SetBestHeaderHeightForTest(102);
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    ASSERT_EQ(LegacyStateOf(f),WalletManager::LegacyTransparentState::Complete);
    EXPECT_EQ(rows("SELECT count(*) FROM transactions WHERE txid='"+spender+"'"),0);
    EXPECT_EQ(rows("SELECT count(*) FROM utxos WHERE txid='"+coin_txid+"' AND vout=0 AND is_spent=0"),1);

    // The cancelled send mines after all.
    (void)f.Mine(send);
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    const auto balance=LegacyBalanceReply(f);
    EXPECT_FALSE(balance.isMember("error_code")) << balance.toStyledString();
    EXPECT_EQ(rows("SELECT count(*) FROM utxos WHERE txid='"+coin_txid+"' AND vout=0 AND is_spent=1 "
        "AND spent_txid='"+spender+"' AND spent_height=103"),1);
    EXPECT_EQ(rows("SELECT count(*) FROM utxos WHERE txid='"+spender+"' AND height=103 AND is_spent=0"),
        transparent_change?1:0);
    const double change=transparent_change?double(coin_amount-600000)/100000000.0:0.0;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_NEAR(use->Wallet().getBalance().total,
            historical_total+double(first_mined)/100000000.0-double(coin_amount)/100000000.0+change,0.00000001);
    }
    // And it keeps following new blocks.
    const auto later=f.MineToWallet();
    (void)later;
    error.clear();
    EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_FALSE(LegacyBalanceReply(f).isMember("error_code"));
}
} // namespace

TEST(WalletV3RecoveryRoute, CancelledSendThatMinesLaterIsFollowedWithChange) {
    CancelledSendThatMinesLaterIsFollowed(true);
}
TEST(WalletV3RecoveryRoute, CancelledSendThatMinesLaterIsFollowedWithoutChange) {
    CancelledSendThatMinesLaterIsFollowed(false);
}

// The old spendUTXO writer marked a coin spent without saying by what or at
// which height. When the checked chain shows the coin created but not (yet)
// spent, that spend is not synced yet while the node is behind its headers
// (or does not know its best header). At a known tip it never confirmed: the
// spend is cancelled and the coin counts again. It is never "history not on
// this chain": the coin itself is on the chain.
TEST(WalletV3RecoveryRoute, LegacySpendWithoutHeightIsNotSyncedYetOrCancelled) {
    CanonicalRecoveryFixture f(false,true);
    const auto [historical_amount,historical_total]=f.PrepareFundedHistoricalWallet();
    (void)historical_amount;
    f.DowngradeToPreIdentityTransparentWallet();
    const auto mined=f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    NativeV3IndexScope scope(f,"v3-legacy-spend-unseen-index");
    LegacyWalletSql(f,"UPDATE utxos SET is_spent=1,spent_txid=NULL,spent_height=NULL "
        "WHERE id=(SELECT id FROM utxos WHERE is_spent=0 AND height>0 ORDER BY id LIMIT 1)");

    f.f.service->SetBestHeaderHeightForTest(150);
    std::string error;
    EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::Deferred);
    const auto syncing=LegacyBalanceReply(f);
    EXPECT_EQ(syncing["error_code"].asString(),"wallet_balance_not_current") << syncing.toStyledString();
    EXPECT_TRUE(syncing["retryable"].asBool());

    f.f.service->SetBestHeaderHeightForTest(102);
    error.clear();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.f.service->SetBestHeaderHeightForTest(std::nullopt);
    const auto at_tip=LegacyBalanceReply(f);
    EXPECT_FALSE(at_tip.isMember("error_code")) << at_tip.toStyledString();
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_NEAR(use->Wallet().getBalance().total,
        historical_total+double(mined)/100000000.0,0.00000001);
}

// The "history but no coins" shape of a real copied wallet: no utxos rows at
// all. Reconcile inserts every chain coin, so the balance is the chain's.
TEST(WalletV3RecoveryRoute, LegacyWalletWithHistoryButNoCoinRowsGetsTheChainBalance) {
    CanonicalRecoveryFixture f(false,true);
    const auto [historical_amount,historical_total]=f.PrepareFundedHistoricalWallet();
    (void)historical_amount;
    f.DowngradeToPreIdentityTransparentWallet();
    const auto mined=f.MineToWallet();
    NativeV3IndexScope scope(f,"v3-history-no-coins-index");
    LegacyWalletSql(f,"DELETE FROM utxos");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_EQ(LegacyStateOf(f),WalletManager::LegacyTransparentState::Complete);
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_NEAR(use->Wallet().getBalance().total,
        historical_total+double(mined)/100000000.0,0.00000001);
}

// #939 native sends: a native-complete wallet on a v3 node sends transparent
// funds through the recovered-v3 payment owner. Change goes to a pooled
// change-chain script sealed at enrollment, staging preserves both receipts,
// a second send cannot reuse the reserved input, and the confirmed spend is
// delivered through ordinary v3 delivery and survives a restart.
TEST(WalletV3NativeSpend, NativeWalletSendsWithPooledChangeAndKeepsReceipts) {
    CanonicalRecoveryFixture f(true,true);   // restored native wallet with a funded H101 coin
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,102u);
    NativeV3IndexScope v3(f,"v3-native-spend-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        ASSERT_EQ(use->Wallet().AcquireDatabaseLease()->NativeV3TransparentState(),
            WalletManager::NativeV3State::Complete);
        EXPECT_EQ(NativeTestCount(use->Wallet(),"SELECT count(DISTINCT idx) FROM addresses "
            "WHERE account=0 AND change=1 AND idx BETWEEN 0 AND 19"),20) << "pooled change chain";
    }
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    const auto ready=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(ready.isMember("error")) << ready.toStyledString();
    EXPECT_TRUE(ready["send_ready"].asBool()) << ready.toStyledString();
    EXPECT_EQ(ready["send_scope"].asString(),"transparent_native_v3");
    EXPECT_FALSE(ready.isMember("wallet_scope"));
    EXPECT_FALSE(ready.isMember("send_unavailable_code"));
    ASSERT_TRUE(ready["spendable"].isNumeric()) << ready.toStyledString();
    EXPECT_GT(ready["spendable"].asDouble(),0.0);
    const auto info=rpc_context_wallet_getwalletinfo(request,din::obj());
    EXPECT_TRUE(info["send_ready"].asBool()) << info.toStyledString();
    EXPECT_EQ(info["send_scope"].asString(),"transparent_native_v3");
    const auto status=rpc_context_wallet_getstatus(request,din::obj());
    ASSERT_FALSE(status.isMember("error")) << status.toStyledString();
    EXPECT_TRUE(status["send_ready"].asBool()) << status.toStyledString();
    EXPECT_EQ(status["send_scope"].asString(),"transparent_native_v3");
    EXPECT_FALSE(status.isMember("wallet_scope")) << status.toStyledString();
    EXPECT_DOUBLE_EQ(status["spendable_balance"].asDouble(),ready["spendable"].asDouble());
    const double before_total=ready["total"].asDouble();

    din::Json payment=din::obj();
    payment["address"]=OrchardMiningPayout;payment["amount_una"]=Json::UInt64(100000);payment["fee_rate"]=1;
    const auto sent=rpc_context_wallet_sendtoaddress(request,payment);
    ASSERT_EQ(sent["status"].asString(),"signed_and_submitted") << sent.toStyledString();
    ASSERT_TRUE(sent["accepted"].asBool()) << sent.toStyledString();
    const auto change=sent["change_address"].asString();
    const auto change_una=sent["change_amount_una"].asInt64();
    const auto fee_una=sent["fee_paid_una"].asInt64();
    ASSERT_GT(change_una,0);
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(NativeTestCount(use->Wallet(),"SELECT count(*) FROM addresses WHERE account=0 AND change=1 "
            "AND address='"+change+"'"),1) << "change must go to a pooled change script: " << change;
        EXPECT_EQ(use->Wallet().getPendingPayments().size(),1u);
    }
    // Staging kept both receipts: the balance read is still certified.
    const auto staged=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(staged.isMember("error")) << staged.toStyledString();
    // The single mature input cannot be reused: first the mempool shows it
    // spent; with the body evicted, the durable payment reservation refuses.
    const auto sent_txid=uint256::FromHexUnsafe(sent["txid"].asString());
    const auto entry=f.f.ingress->mempool().getMempoolEntry(sent_txid);
    ASSERT_TRUE(entry);
    const auto second=rpc_context_wallet_sendtoaddress(request,payment);
    EXPECT_TRUE(second.isMember("error")) << second.toStyledString();
    EXPECT_FALSE(second.isMember("txid"));
    ASSERT_TRUE(f.f.ingress->mempool().removeTransaction(sent_txid));
    const auto third=rpc_context_wallet_sendtoaddress(request,payment);
    EXPECT_NE(third["error"].asString().find("locked=1"),std::string::npos) << third.toStyledString();
    EXPECT_FALSE(third.isMember("txid"));
    EXPECT_EQ(f.wallet->get().getPendingPayments().size(),1u);
    const auto staged_again=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(staged_again.isMember("error")) << staged_again.toStyledString();

    (void)f.Mine(entry->tx);
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    const auto check_after=[&](const char* phase,bool inventory_authenticatable) {
        SCOPED_TRACE(phase);
        {
            auto use=WalletService::AcquireWalletUse(f.wallet);
            auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
            const auto session=use->Wallet().AcquireDatabaseLease()->Session();
            const auto indexed=RuntimeIndexDelivery::ReadForWalletV3(use->Wallet(),index->Index(),session);
            const auto ordinary=RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session);
            ASSERT_TRUE(indexed);ASSERT_TRUE(ordinary);
            EXPECT_EQ(indexed->cursor,ordinary->cursor);
            EXPECT_EQ(indexed->tip_height,103u);
            EXPECT_EQ(NativeTestCount(use->Wallet(),"SELECT count(*) FROM utxos WHERE address='"+change+
                "' AND is_spent=0 AND amount="+std::to_string(change_una)),1);
        }
        const auto after=rpc_context_wallet_getbalance(request,din::obj());
        ASSERT_FALSE(after.isMember("error")) << after.toStyledString();
        EXPECT_NEAR(after["total"].asDouble(),before_total-double(100000+fee_una)/1e8,1e-8);
        // A locked restart cannot authenticate the Orchard ownership
        // inventory yet, so it cannot claim send readiness until unlock.
        EXPECT_EQ(after["send_ready"].asBool(),inventory_authenticatable)
            << after.toStyledString();
        if (!inventory_authenticatable)
            EXPECT_EQ(after["send_unavailable_code"].asString(),"wallet_locked")
                << after.toStyledString();
    };
    check_after("delivered",true);
    f.wallet->Stop();
    f.context.wallet.reset();
    f.wallet.reset();
    f.wallet=std::make_shared<WalletService>();
    f.context.wallet=f.wallet;
    auto reopened=std::make_unique<UTXOIndex>(v3.path.string());
    ASSERT_TRUE(reopened->InitializeFullArchiveV3MetadataOnly());
    auto closed=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(*f.f.service,std::move(reopened));
    ASSERT_TRUE(closed);closed.reset();
    ASSERT_TRUE(f.wallet->Init(f.context));
    ASSERT_TRUE(f.wallet->Start());
    check_after("restarted",false);
    // A second send spends the confirmed change coin (a change-chain key
    // signs), the retained confirmed payment does not block it, and its
    // change rotates to the next unused pooled change script.
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet("canonical-fixture-pass",0);
    check_after("unlocked",true);
    const auto again=rpc_context_wallet_sendtoaddress(request,payment);
    ASSERT_EQ(again["status"].asString(),"signed_and_submitted") << again.toStyledString();
    ASSERT_TRUE(again["accepted"].asBool()) << again.toStyledString();
    const auto change2=again["change_address"].asString();
    EXPECT_NE(change2,change);
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM addresses WHERE account=0 AND change=1 AND idx=1 AND address='"+change2+"'"),1)
        << change2;
    const auto entry2=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(again["txid"].asString()));
    ASSERT_TRUE(entry2);
    (void)f.Mine(entry2->tx);
    ASSERT_EQ(f.f.service->GetActiveTip()->height,104u);
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto indexed=RuntimeIndexDelivery::ReadForWalletV3(use->Wallet(),index->Index(),session);
        const auto ordinary=RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session);
        ASSERT_TRUE(indexed);ASSERT_TRUE(ordinary);
        EXPECT_EQ(indexed->cursor,ordinary->cursor);
        EXPECT_EQ(indexed->tip_height,104u);
    }
    const auto final_balance=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(final_balance.isMember("error")) << final_balance.toStyledString();
    EXPECT_NEAR(final_balance["total"].asDouble(),
        before_total-double(200000+fee_una+again["fee_paid_una"].asInt64())/1e8,1e-8);
    f.wallet->Stop();
}

// #939 native sends refuse when the wallet is not native-complete, when the
// signing key is locked, and when the receipts no longer match the tip. No
// refusal stages a payment. An incomplete legacy Orchard inventory keeps
// refusing even after native transparent recovery.
TEST(WalletV3NativeSpend, NativeSendRefusesPendingLockedAndStaleReceipt) {
    CanonicalRecoveryFixture f(true,true);
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-spend-refusal-index");
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    din::Json payment=din::obj();
    payment["address"]=OrchardMiningPayout;payment["amount_una"]=Json::UInt64(100000);payment["fee_rate"]=1;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        auto lease=use->Wallet().AcquireDatabaseLease();
        ASSERT_FALSE(lease->BeginNativeTransparentMigrationV3(index->Index(),lease->Session()).empty());
    }
    const auto pending=rpc_context_wallet_sendtoaddress(request,payment);
    EXPECT_EQ(pending["error_code"].asString(),"wallet_balance_not_current") << pending.toStyledString();
    EXPECT_FALSE(pending.isMember("txid"));
    EXPECT_TRUE(f.wallet->get().getPendingPayments().empty());
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    // v8.2.5: sendmany and the bound pool/swap dispatch now pay through the
    // native v3 owner (one recipient, change on a sealed script); a payment
    // to several recipients is still refused by that owner, nothing retained.
    f.context.tx_ingress=f.f.ingress.get();
    din::Json many(Json::arrayValue);din::Json recipients=din::obj();
    recipients[OrchardMiningPayout]=0.001;
    recipients[bech32::Encode("rdin",1,std::vector<uint8_t>(32,0x22),bech32::Encoding::BECH32M)]=0.001;
    many.append(recipients);
    const auto sent_many=rpc_context_wallet_sendmany(request,many);
    EXPECT_NE(sent_many["error"].asString().find("one recipient"),std::string::npos) << sent_many.toStyledString();
    EXPECT_FALSE(sent_many.isMember("txid"));
    EXPECT_TRUE(f.wallet->get().getPendingPayments().empty());
    f.context.tx_ingress=nullptr;
    // The payment owner itself refuses a native transaction whose change pays
    // a script outside the sealed domain, whoever built it.
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        std::vector<CanonicalWalletUTXO> coins;
        for(const auto& utxo:use->Wallet().listUnspentUTXOs(1,9999999)) {
            if(!utxo.is_mature||utxo.is_coinbase)continue;
            CanonicalWalletUTXO coin;coin.txid=uint256::FromHexUnsafe(utxo.txid);coin.vout=utxo.vout;
            coin.value=AmountUna::Una(utxo.amount_una);coin.path=utxo.derivation_path;coin.height=utxo.height;
            coin.is_coinbase=utxo.is_coinbase;ASSERT_TRUE(util::unhex(utxo.script_pubkey,coin.spk));
            coins.push_back(coin);
        }
        ASSERT_FALSE(coins.empty());
        BuildOptions options;options.fee_rate=1;
        options.change_address=bech32::Encode("rdin",1,std::vector<uint8_t>(32,0x11),bech32::Encoding::BECH32M);
        ASSERT_FALSE(options.change_address.empty());
        const auto built=UnsignedTxBuilder::Build(coins,{TxOutputRequest(OrchardMiningPayout,100000)},options);
        ASSERT_TRUE(built.success) << built.error;
        const auto identity=CaptureWalletSigningIdentity(use->Wallet(),"canonical-recovery");
        const auto signed_payment=f.f.service->signAndStageWalletPayment(use->Wallet(),identity,built.unsigned_tx,
            PendingPaymentIntent{OrchardMiningPayout,100000,""});
        EXPECT_FALSE(signed_payment.success);
        EXPECT_NE(signed_payment.error.find("sealed script domain"),std::string::npos) << signed_payment.error;
        EXPECT_TRUE(use->Wallet().getPendingPayments().empty());
    }
    WalletService::AcquireWalletUse(f.wallet)->Wallet().lockWallet();
    const auto locked=rpc_context_wallet_sendtoaddress(request,payment);
    EXPECT_EQ(locked["error"].asString(),"Wallet is locked. Use wallet.unlock first.") << locked.toStyledString();
    EXPECT_FALSE(locked.isMember("txid"));
    EXPECT_TRUE(f.wallet->get().getPendingPayments().empty());
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet("canonical-fixture-pass",0);
    f.MineEmpty();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
    const auto stale=rpc_context_wallet_sendtoaddress(request,payment);
    EXPECT_EQ(stale["error_code"].asString(),"wallet_balance_not_current") << stale.toStyledString();
    EXPECT_FALSE(stale.isMember("txid"));
    EXPECT_TRUE(f.wallet->get().getPendingPayments().empty());
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    // This fixture stages a legacy snapshot without a matching authenticated
    // catalog. It must not claim send readiness or sign around that owner.
    f.EnrollAccount();
    const auto orchard_balance=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(orchard_balance.isMember("error")) << orchard_balance.toStyledString();
    EXPECT_FALSE(orchard_balance["send_ready"].asBool()) << orchard_balance.toStyledString();
    EXPECT_EQ(orchard_balance["send_unavailable_code"].asString(),"wallet_native_send_unavailable_on_v3");
    EXPECT_TRUE(orchard_balance["spendable"].isNull());
    const auto orchard_status=rpc_context_wallet_getstatus(request,din::obj());
    EXPECT_FALSE(orchard_status["send_ready"].asBool()) << orchard_status.toStyledString();
    EXPECT_EQ(orchard_status["send_unavailable_code"].asString(),"wallet_native_send_unavailable_on_v3");
    EXPECT_TRUE(orchard_status["spendable_balance"].isNull()) << orchard_status.toStyledString();
    const auto orchard_send=rpc_context_wallet_sendtoaddress(request,payment);
    EXPECT_EQ(orchard_send["error_code"].asString(),"wallet_native_send_unavailable_on_v3")
        << orchard_send.toStyledString();
    EXPECT_TRUE(f.wallet->get().getPendingPayments().empty());
}

namespace {
// #939 phase 2 helpers.
std::string NativeChainAddress(WalletManager& wallet,int change,int index) {
    auto lease=wallet.AcquireDatabaseLease();sqlite3_stmt* q=nullptr;
    OrchardAdmissionFixture::Require(sqlite3_prepare_v2(lease->Database(),
        "SELECT address FROM addresses WHERE account=0 AND change=? AND idx=?",-1,&q,nullptr)==SQLITE_OK);
    sqlite3_bind_int(q,1,change);sqlite3_bind_int(q,2,index);
    OrchardAdmissionFixture::Require(sqlite3_step(q)==SQLITE_ROW);
    std::string address(reinterpret_cast<const char*>(sqlite3_column_text(q,0)));
    sqlite3_finalize(q);return address;
}
int NativeReceiveRows(WalletManager& wallet) {
    return NativeTestCount(wallet,"SELECT count(*) FROM addresses WHERE account=0 AND change=0");
}
din::Json NativeIssue(const ExecutionContext& request,const char* type=nullptr,const char* label=nullptr) {
    din::Json params(Json::arrayValue);
    if(type||label)params.append(type?type:"taproot");
    if(label)params.append(label);
    return rpc_context_wallet_getnewaddress(request,params);
}
// Both v3 receipts are present and agree (a guarded write would null the
// ordinary receipt; a domain change would make ReadForWallet throw).
void ExpectNativeReceiptsCurrent(CanonicalRecoveryFixture& f,uint32_t height) {
    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
    const auto session=use->Wallet().AcquireDatabaseLease()->Session();
    const auto indexed=RuntimeIndexDelivery::ReadForWalletV3(use->Wallet(),index->Index(),session);
    const auto ordinary=RuntimeOrdinaryDelivery::ReadForWallet(use->Wallet(),session);
    ASSERT_TRUE(indexed);ASSERT_TRUE(ordinary);
    EXPECT_EQ(indexed->cursor,ordinary->cursor);
    EXPECT_EQ(indexed->tip_height,height);
    EXPECT_EQ(ordinary->tip_height,height);
}
WalletManager::NativeV3State NativeState(CanonicalRecoveryFixture& f) {
    auto use=WalletService::AcquireWalletUse(f.wallet);
    return use->Wallet().AcquireDatabaseLease()->NativeV3TransparentState();
}
void RestartNativeWallet(CanonicalRecoveryFixture& f,NativeV3IndexScope& v3) {
    f.wallet->Stop();
    f.context.wallet.reset();
    f.wallet.reset();
    f.wallet=std::make_shared<WalletService>();
    f.context.wallet=f.wallet;
    auto reopened=std::make_unique<UTXOIndex>(v3.path.string());
    OrchardAdmissionFixture::Require(reopened->InitializeFullArchiveV3MetadataOnly());
    auto closed=ShieldedStateStartupTestAccess::SwapWalletIndexForRpc(*f.f.service,std::move(reopened));
    OrchardAdmissionFixture::Require(bool(closed));closed.reset();
    OrchardAdmissionFixture::Require(f.wallet->Init(f.context));
    OrchardAdmissionFixture::Require(f.wallet->Start());
}
} // namespace

// #939 phase 2: a native-complete wallet hands out its pre-derived, sealed
// receive pool. Issuance and labels write only the unguarded pool table, so
// both receipts stay valid; pre-enrollment receive addresses and the change
// chain are never handed out; listaddresses shows what was issued; funds to
// an issued address are delivered; the state survives a restart.
TEST(WalletV3NativePool, IssuesUnissuedPoolAddressesKeepingReceipts) {
    CanonicalRecoveryFixture f(false,false);
    const auto first=f.MineToWallet();
    int pre=0;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        pre=NativeTestCount(use->Wallet(),
            "SELECT COALESCE(MAX(idx),-1)+1 FROM addresses WHERE account=0 AND change=0");
    }
    ASSERT_GE(pre,1);
    NativeV3IndexScope v3(f,"v3-native-pool-issue-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ASSERT_EQ(NativeState(f),WalletManager::NativeV3State::Complete);
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    std::string pool_rent,pool_food,unissued,change0;
    int rows_before=0;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        rows_before=NativeTestCount(use->Wallet(),"SELECT count(*) FROM addresses");
        pool_rent=NativeChainAddress(use->Wallet(),0,pre);
        pool_food=NativeChainAddress(use->Wallet(),0,pre+1);
        unissued=NativeChainAddress(use->Wallet(),0,pre+5);
        change0=NativeChainAddress(use->Wallet(),1,0);
    }
    const auto issued=NativeIssue(request,"taproot","rent");
    ASSERT_FALSE(issued.isMember("error")) << issued.toStyledString();
    EXPECT_EQ(issued["address"].asString(),pool_rent) << "the first unissued pooled receive script";
    EXPECT_EQ(issued["address_type"].asString(),"taproot");
    const auto second=NativeIssue(request);
    ASSERT_FALSE(second.isMember("error")) << second.toStyledString();
    EXPECT_EQ(second["address"].asString(),pool_food);
    // Nothing was derived and no guarded table was written.
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM addresses"),rows_before);
    ExpectNativeReceiptsCurrent(f,102);
    const auto balance=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(balance.isMember("error")) << balance.toStyledString();
    // Labels live in the pool row, not the guarded addresses table.
    din::Json get_rent(Json::arrayValue);get_rent.append(pool_rent);
    EXPECT_EQ(rpc_context_wallet_getlabel(request,get_rent)["label"].asString(),"rent");
    din::Json set_food(Json::arrayValue);set_food.append(pool_food);set_food.append("food");
    const auto labelled=rpc_context_wallet_setlabel(request,set_food);
    EXPECT_TRUE(labelled["success"].asBool()) << labelled.toStyledString();
    din::Json get_food(Json::arrayValue);get_food.append(pool_food);
    EXPECT_EQ(rpc_context_wallet_getlabel(request,get_food)["label"].asString(),"food");
    // An unissued pool script is not the user's to label yet.
    din::Json set_unissued(Json::arrayValue);set_unissued.append(unissued);set_unissued.append("nope");
    EXPECT_TRUE(rpc_context_wallet_setlabel(request,set_unissued).isMember("error"));
    ExpectNativeReceiptsCurrent(f,102);
    // listaddresses shows issued (labelled) and pre-enrollment receive
    // addresses, never the unissued pool or the unused change chain.
    {
        const auto listed=rpc_context_wallet_listaddresses(request,din::obj());
        ASSERT_TRUE(listed.isArray()) << listed.toStyledString();
        std::map<std::string,std::string> shown;
        for(const auto& row:listed)shown[row["address"].asString()]=row["label"].asString();
        EXPECT_TRUE(shown.contains(f.receive_address));
        ASSERT_TRUE(shown.contains(pool_rent));EXPECT_EQ(shown[pool_rent],"rent");
        ASSERT_TRUE(shown.contains(pool_food));EXPECT_EQ(shown[pool_food],"food");
        EXPECT_FALSE(shown.contains(unissued));
        EXPECT_FALSE(shown.contains(change0));
    }
    // v8.2.4: P2MR comes from the P2MR pool sealed with the same receipts
    // (filled at enrollment): two distinct addresses, receipts untouched.
    const auto p2mr=NativeIssue(request,"p2mr");
    ASSERT_TRUE(p2mr.isMember("address")) << p2mr.toStyledString();
    EXPECT_TRUE(p2mr["address"].asString().starts_with("rdin1r")) << p2mr.toStyledString();
    const auto p2mr_next=NativeIssue(request,"p2mr");
    ASSERT_TRUE(p2mr_next.isMember("address")) << p2mr_next.toStyledString();
    EXPECT_NE(p2mr_next["address"].asString(),p2mr["address"].asString());
    // The legacy derivation path stays closed (defense in depth).
    EXPECT_TRUE(WalletService::AcquireWalletUse(f.wallet)->Wallet().getNewAddress().empty());
    ExpectNativeReceiptsCurrent(f,102);

    // Funds to an issued address are delivered by ordinary v3 delivery.
    f.receive_address=pool_food;
    const auto paid=f.MineToWallet();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ExpectNativeReceiptsCurrent(f,103);
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM utxos WHERE address='"+pool_food+"'"),1);
    const auto delivered=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(delivered.isMember("error")) << delivered.toStyledString();
    EXPECT_NEAR(delivered["total"].asDouble(),double(first+paid)/1e8,1e-8);

    // Issuance and labels survive a restart; issuance resumes after them.
    RestartNativeWallet(f,v3);
    EXPECT_EQ(rpc_context_wallet_getlabel(request,get_rent)["label"].asString(),"rent");
    EXPECT_EQ(rpc_context_wallet_getlabel(request,get_food)["label"].asString(),"food");
    const auto third=NativeIssue(request);
    ASSERT_FALSE(third.isMember("error")) << third.toStyledString();
    EXPECT_EQ(third["address"].asString(),
        NativeChainAddress(WalletService::AcquireWalletUse(f.wallet)->Wallet(),0,pre+2));
    ExpectNativeReceiptsCurrent(f,103);
    f.wallet->Stop();
}

// #939 phase 2: crossing the low-water mark never extends inline in the RPC.
// The runtime worker derives the next 20 receive scripts, re-runs coverage
// over the grown domain, reconciles and returns to Complete; issuance then
// continues into the new scripts and funds sent to one are delivered.
TEST(WalletV3NativePool, LowWaterExtensionIsWorkerDrivenAndCovered) {
    CanonicalRecoveryFixture f(false,false);
    const auto first=f.MineToWallet();
    int pre=0;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        pre=NativeTestCount(use->Wallet(),
            "SELECT COALESCE(MAX(idx),-1)+1 FROM addresses WHERE account=0 AND change=0");
    }
    NativeV3IndexScope v3(f,"v3-native-pool-extend-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    int change_rows=0;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        ASSERT_EQ(NativeReceiveRows(use->Wallet()),WalletManager::kNativeV3ReceivePool);
        change_rows=NativeTestCount(use->Wallet(),"SELECT count(*) FROM addresses WHERE account=0 AND change=1");
    }
    // Issue until fewer than 5 unissued receive scripts remain.
    std::vector<std::string> handed;
    int unissued=WalletManager::kNativeV3ReceivePool-pre; // pre-enrollment rows count as issued
    while(unissued>=5) {
        const auto issued=NativeIssue(request);
        ASSERT_FALSE(issued.isMember("error")) << issued.toStyledString();
        handed.push_back(issued["address"].asString());--unissued;
    }
    ASSERT_FALSE(handed.empty());
    ASSERT_EQ(handed.front(),NativeChainAddress(WalletService::AcquireWalletUse(f.wallet)->Wallet(),0,pre));
    // The RPC derived nothing and changed no state: the worker owns it.
    EXPECT_EQ(NativeReceiveRows(WalletService::AcquireWalletUse(f.wallet)->Wallet()),WalletManager::kNativeV3ReceivePool);
    EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Complete);
    ExpectNativeReceiptsCurrent(f,102);
    {
        RuntimeDeliveryWorker worker(f.f.service,f.wallet,
            RuntimeDeliveryWorker::Limits{1,std::chrono::milliseconds(20)});
        worker.Start();
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(60);
        for(;;) {
            {
                auto use=WalletService::AcquireWalletUse(f.wallet);
                auto lease=use->Wallet().AcquireDatabaseLease();
                const bool grown=lease->NativeV3TransparentState()==WalletManager::NativeV3State::Complete;
                lease.reset();
                if(grown && NativeReceiveRows(use->Wallet())==2*WalletManager::kNativeV3ReceivePool)break;
            }
            ASSERT_LT(std::chrono::steady_clock::now(),deadline) << "the worker did not extend the pool";
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        worker.Stop();
    }
    // The extension grew only the low chain and resealed both receipts.
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM addresses WHERE account=0 AND change=1"),change_rows);
    ExpectNativeReceiptsCurrent(f,102);
    std::string grown_address;
    for(int i=0;i<4;++i) {
        const auto issued=NativeIssue(request);
        ASSERT_FALSE(issued.isMember("error")) << issued.toStyledString();
        EXPECT_EQ(issued["address"].asString(),
            NativeChainAddress(WalletService::AcquireWalletUse(f.wallet)->Wallet(),0,16+i));
    }
    const auto next=NativeIssue(request);
    ASSERT_FALSE(next.isMember("error")) << next.toStyledString();
    grown_address=next["address"].asString();
    EXPECT_EQ(grown_address,NativeChainAddress(WalletService::AcquireWalletUse(f.wallet)->Wallet(),0,20));
    ExpectNativeReceiptsCurrent(f,102);
    f.receive_address=grown_address;
    const auto paid=f.MineToWallet();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ExpectNativeReceiptsCurrent(f,103);
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM utxos WHERE address='"+grown_address+"'"),1);
    const auto balance=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(balance.isMember("error")) << balance.toStyledString();
    EXPECT_NEAR(balance["total"].asDouble(),double(first+paid)/1e8,1e-8);
}

namespace {
std::string NativeTestText(WalletManager& wallet,const std::string& sql) {
    auto lease=wallet.AcquireDatabaseLease();sqlite3_stmt* q=nullptr;
    OrchardAdmissionFixture::Require(sqlite3_prepare_v2(lease->Database(),sql.c_str(),-1,&q,nullptr)==SQLITE_OK);
    OrchardAdmissionFixture::Require(sqlite3_step(q)==SQLITE_ROW);
    const auto* text=reinterpret_cast<const char*>(sqlite3_column_text(q,0));
    std::string value=text?std::string(text,sqlite3_column_bytes(q,0)):std::string();
    sqlite3_finalize(q);return value;
}
int NativePreEnrollmentReceive(CanonicalRecoveryFixture& f) {
    return NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT COALESCE(MAX(idx),-1)+1 FROM addresses WHERE account=0 AND change=0");
}
bool NativeOrdinarySealed(CanonicalRecoveryFixture& f) {
    return NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT runtime_ordinary_receipt IS NOT NULL AND runtime_ordinary_invalid=0 FROM wallet_meta WHERE id=1")==1;
}
bool NativeIndexReceiptReadable(CanonicalRecoveryFixture& f) {
    try {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        return bool(RuntimeIndexDelivery::ReadForWalletV3(use->Wallet(),index->Index(),session));
    } catch(const std::exception&) { return false; }
}
bool NativeBeginExtension(CanonicalRecoveryFixture& f) {
    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
    auto lease=use->Wallet().AcquireDatabaseLease();
    return lease->BeginNativePoolExtensionV3(index->Index(),lease->Session());
}
// Issue receive addresses until exactly `left` unissued ones remain.
std::vector<std::string> NativeIssueDownTo(const ExecutionContext& request,int unissued,int left) {
    std::vector<std::string> handed;
    while(unissued>left) {
        const auto issued=NativeIssue(request);
        OrchardAdmissionFixture::Require(!issued.isMember("error"));
        handed.push_back(issued["address"].asString());--unissued;
    }
    return handed;
}
} // namespace

// #939 phase 2: an extension interrupted at each of its commit points stays
// fail-closed native Pending and resumes. E0: the extension transaction
// itself fails (nothing durable, still Complete). E1: extension committed,
// no coverage yet. E2: the pre-extension index receipt is retired but the
// index commit fails. E3: index committed, ordinary commit fails. While
// Pending, reads refuse but the older (sealed) generation still issues.
TEST(WalletV3NativePool, InterruptedExtensionStaysFailClosedThenResumes) {
    CanonicalRecoveryFixture f(false,false);
    const auto first=f.MineToWallet();
    const int pre=NativePreEnrollmentReceive(f);
    NativeV3IndexScope v3(f,"v3-native-pool-interrupt-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    (void)NativeIssueDownTo(request,WalletManager::kNativeV3ReceivePool-pre,5);
    const int rows=NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),"SELECT count(*) FROM addresses");
    const int pooled=NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM native_v3_address_pool");

    // E0: the extension transaction fails at its last write (the state flip).
    ASSERT_EQ(sqlite3_exec(WalletService::AcquireWalletUse(f.wallet)->Wallet().getCurrentDatabase(),
        "CREATE TEMP TRIGGER inject_extension_failure BEFORE UPDATE OF runtime_native_v3_state_v1 ON wallet_meta "
        "BEGIN SELECT RAISE(ABORT,'injected extension failure'); END",nullptr,nullptr,nullptr),SQLITE_OK);
    (void)NativeIssue(request); // 4 left: below the low-water mark
    EXPECT_THROW((void)NativeBeginExtension(f),std::exception);
    EXPECT_NE(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::Deferred) << "a refused extension keeps Complete delivery: " << error;
    EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Complete);
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),"SELECT count(*) FROM addresses"),rows);
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM native_v3_address_pool"),pooled);
    ExpectNativeReceiptsCurrent(f,102);
    ASSERT_EQ(sqlite3_exec(WalletService::AcquireWalletUse(f.wallet)->Wallet().getCurrentDatabase(),
        "DROP TRIGGER temp.inject_extension_failure",nullptr,nullptr,nullptr),SQLITE_OK);

    // E1: the extension commits; no coverage has run.
    ASSERT_TRUE(NativeBeginExtension(f));
    EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Pending);
    EXPECT_FALSE(NativeOrdinarySealed(f));
    EXPECT_EQ(NativeReceiveRows(WalletService::AcquireWalletUse(f.wallet)->Wallet()),
        2*WalletManager::kNativeV3ReceivePool);
    const auto check_pending=[&](const char* phase) {
        SCOPED_TRACE(phase);
        EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Pending);
        const auto balance=rpc_context_wallet_getbalance(request,din::obj());
        EXPECT_EQ(balance["error_code"].asString(),"wallet_balance_not_current") << balance.toStyledString();
        EXPECT_FALSE(balance.isMember("total"));
        const auto listed=rpc_context_wallet_listaddresses(request,din::obj());
        EXPECT_FALSE(listed.isArray()) << "listaddresses must refuse while Pending";
        EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
            "SELECT count(*) FROM native_v3_address_pool WHERE generation=1 AND issued=1"),0)
            << "no script of the unsealed generation is ever issued";
    };
    check_pending("E1");
    // The sealed older generation still issues while extending.
    const auto during=NativeIssue(request);
    ASSERT_FALSE(during.isMember("error")) << during.toStyledString();
    EXPECT_EQ(during["address"].asString(),
        NativeChainAddress(WalletService::AcquireWalletUse(f.wallet)->Wallet(),0,WalletManager::kNativeV3ReceivePool-4));
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT generation FROM native_v3_address_pool WHERE address='"+during["address"].asString()+"'"),0);

    // E2 / E3: the coverage reconcile fails at its index, then ordinary commit.
    for(const int fail_at:{1,2}) {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto coverage=f.f.service->getRuntimeWalletCoverageV3(use->Wallet(),session,index->Index());
        ASSERT_TRUE(coverage.ok()) << static_cast<int>(coverage.status());
        int commits=0;
        EXPECT_THROW(RuntimeOrdinaryDelivery::ReconcileNativeTransparentCoverageV3(
            use->Wallet(),index->Index(),**coverage,[&](const auto& commit) {
                auto selected=f.f.service->AcquireBlockIngressActivationLock();
                if(++commits==fail_at)throw std::runtime_error("injected commit failure");
                commit();
            }),std::runtime_error);
        EXPECT_EQ(commits,fail_at);
        index.reset();use.reset();
        check_pending(fail_at==1?"E2":"E3");
        // E2: the pre-extension index receipt was retired; E3: resealed over
        // the grown domain while the ordinary receipt is still absent.
        EXPECT_EQ(NativeIndexReceiptReadable(f),fail_at==2);
        EXPECT_FALSE(NativeOrdinarySealed(f));
    }
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Complete);
    ExpectNativeReceiptsCurrent(f,102);
    const auto balance=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(balance.isMember("error")) << balance.toStyledString();
    EXPECT_NEAR(balance["total"].asDouble(),double(first)/1e8,1e-8);
    // The resealed generation now issues after the older remainder.
    std::vector<std::string> rest;
    for(int i=0;i<4;++i) {
        const auto issued=NativeIssue(request);
        ASSERT_FALSE(issued.isMember("error")) << issued.toStyledString();
        rest.push_back(issued["address"].asString());
    }
    EXPECT_EQ(rest.back(),NativeChainAddress(WalletService::AcquireWalletUse(f.wallet)->Wallet(),0,
        WalletManager::kNativeV3ReceivePool));
}

// #939 phase 2: a native transparent payment staged before an extension
// survives it exactly (sealed owner blob, reserved input, its `send` row),
// the grown coverage keeps its inputs inside proved history, and it then
// confirms with the right balance. Variant: it confirms between the
// extension commit and the coverage replay; only the row's confirmation moves.
TEST(WalletV3NativePool, ExtensionPreservesStagedNativePayment) {
    for(const bool mined_mid_extension:{false,true}) {
        SCOPED_TRACE(mined_mid_extension?"mined between extension and coverage":"pending across extension");
        CanonicalRecoveryFixture f(true,true);   // restored native wallet, funded H101 coin
        (void)f.MineToWallet();
        const int pre=NativePreEnrollmentReceive(f);
        NativeV3IndexScope v3(f,"v3-native-pool-payment-index");
        std::string error;
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
        ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
        const auto ready=rpc_context_wallet_getbalance(request,din::obj());
        ASSERT_FALSE(ready.isMember("error")) << ready.toStyledString();
        const double before_total=ready["total"].asDouble();
        din::Json payment=din::obj();
        payment["address"]=OrchardMiningPayout;payment["amount_una"]=Json::UInt64(100000);payment["fee_rate"]=1;
        const auto sent=rpc_context_wallet_sendtoaddress(request,payment);
        ASSERT_EQ(sent["status"].asString(),"signed_and_submitted") << sent.toStyledString();
        const auto txid=sent["txid"].asString();
        const auto fee_una=sent["fee_paid_una"].asInt64();
        const auto entry=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(txid));
        ASSERT_TRUE(entry);
        const std::string row_sql="SELECT wallet_id||'|'||address||'|'||amount||'|'||category||'|'||label||'|'||"
            "time||'|'||is_coinbase FROM transactions WHERE txid='"+txid+"'";
        const std::string height_sql="SELECT height FROM transactions WHERE txid='"+txid+"'";
        const std::string owner_sql="SELECT hex(pending_payment_owner) FROM wallet_meta WHERE id=1";
        std::string row_before,owner_before;
        {
            auto use=WalletService::AcquireWalletUse(f.wallet);
            row_before=NativeTestText(use->Wallet(),row_sql);
            owner_before=NativeTestText(use->Wallet(),owner_sql);
            ASSERT_FALSE(owner_before.empty());
            ASSERT_EQ(use->Wallet().getPendingPayments().size(),1u);
            EXPECT_EQ(NativeTestCount(use->Wallet(),height_sql),0);
        }
        (void)NativeIssueDownTo(request,WalletManager::kNativeV3ReceivePool-pre,4);
        if(mined_mid_extension) {
            ASSERT_TRUE(NativeBeginExtension(f));
            ASSERT_EQ(NativeState(f),WalletManager::NativeV3State::Pending);
            (void)f.Mine(entry->tx);
            ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
        }
        // The worker's route drives (or resumes) the extension to Complete.
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
        ASSERT_EQ(NativeState(f),WalletManager::NativeV3State::Complete);
        ASSERT_EQ(NativeReceiveRows(WalletService::AcquireWalletUse(f.wallet)->Wallet()),
            2*WalletManager::kNativeV3ReceivePool);
        {
            auto use=WalletService::AcquireWalletUse(f.wallet);
            EXPECT_EQ(NativeTestText(use->Wallet(),owner_sql),owner_before) << "the sealed payment owner is untouched";
            EXPECT_EQ(NativeTestText(use->Wallet(),row_sql),row_before) << "the send history row is untouched";
            const auto payments=use->Wallet().getPendingPayments();
            ASSERT_EQ(payments.size(),1u);
            EXPECT_EQ(payments.front().txid,txid);
            EXPECT_EQ(NativeTestCount(use->Wallet(),height_sql),mined_mid_extension?103:0);
        }
        if(!mined_mid_extension) {
            ExpectNativeReceiptsCurrent(f,102);
            // Its input is still reserved: a second send cannot reuse it.
            const auto again=rpc_context_wallet_sendtoaddress(request,payment);
            EXPECT_TRUE(again.isMember("error")) << again.toStyledString();
            EXPECT_FALSE(again.isMember("txid"));
            (void)f.Mine(entry->tx);
            ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
                WalletService::CanonicalRecovery::AppliedPrefix) << error;
            EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),height_sql),103);
        }
        ExpectNativeReceiptsCurrent(f,103);
        const auto after=rpc_context_wallet_getbalance(request,din::obj());
        ASSERT_FALSE(after.isMember("error")) << after.toStyledString();
        EXPECT_NEAR(after["total"].asDouble(),before_total-double(100000+fee_una)/1e8,1e-8);
        f.wallet->Stop();
    }
}

// #939 phase 2: issuance needs no seed, but an extension does. A locked
// wallet hands out its whole sealed pool (receive chain only), then refuses
// honestly ("unlock required"); its per-block delivery continues and it is
// not extended while locked. Exhausted during an in-flight extension, the
// refusal is the retryable "extending"; the resealed generation then issues.
TEST(WalletV3NativePool, ExhaustionRefusesHonestly) {
    CanonicalRecoveryFixture f(true,false);
    (void)f.MineToWallet();
    const int pre=NativePreEnrollmentReceive(f);
    NativeV3IndexScope v3(f,"v3-native-pool-exhaust-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    WalletService::AcquireWalletUse(f.wallet)->Wallet().lockWallet();
    const auto handed=NativeIssueDownTo(request,WalletManager::kNativeV3ReceivePool-pre,0);
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        for(const auto& address:handed)
            EXPECT_EQ(NativeTestCount(use->Wallet(),"SELECT count(*) FROM addresses WHERE account=0 AND change=0 "
                "AND idx>="+std::to_string(pre)+" AND address='"+address+"'"),1) << "only unissued receive scripts";
        EXPECT_EQ(NativeTestCount(use->Wallet(),"SELECT count(*) FROM native_v3_address_pool WHERE chain=1 AND issued=1"),0);
    }
    const auto locked=NativeIssue(request);
    EXPECT_EQ(locked["error_code"].asString(),"wallet_native_address_pool_unlock_required") << locked.toStyledString();
    EXPECT_FALSE(locked["retryable"].asBool());
    EXPECT_FALSE(locked.isMember("address"));
    // Locked: delivery continues, no extension.
    f.MineEmpty();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Complete);
    EXPECT_EQ(NativeReceiveRows(WalletService::AcquireWalletUse(f.wallet)->Wallet()),WalletManager::kNativeV3ReceivePool);
    ExpectNativeReceiptsCurrent(f,103);
    // Unlocked: an in-flight extension with the sealed pool exhausted.
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet("canonical-fixture-pass",0);
    ASSERT_TRUE(NativeBeginExtension(f));
    const auto extending=NativeIssue(request);
    EXPECT_EQ(extending["error_code"].asString(),"wallet_native_address_pool_extending") << extending.toStyledString();
    EXPECT_TRUE(extending["retryable"].asBool());
    EXPECT_FALSE(extending.isMember("address"));
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM native_v3_address_pool WHERE generation>0 AND issued=1"),0);
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Complete);
    const auto resumed=NativeIssue(request);
    ASSERT_FALSE(resumed.isMember("error")) << resumed.toStyledString();
    EXPECT_EQ(resumed["address"].asString(),
        NativeChainAddress(WalletService::AcquireWalletUse(f.wallet)->Wallet(),0,WalletManager::kNativeV3ReceivePool));
    ExpectNativeReceiptsCurrent(f,103);
}

// #939 phase 2, production shape: a wallet created on a v3 node carries a
// sealed fresh birth, so its extension's coverage replay starts at the
// activation parent even though the wallet already holds delivered coins. A
// missing pre-activation body proves no extension replays from genesis (it
// would defer and leave the wallet Pending).
TEST(WalletV3NativePool, FreshBirthWalletExtendsWithoutGenesisReplay) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    const auto activation=Params().orchard_activation_height;
    ASSERT_GE(f.f.service->GetActiveTip()->height,activation);
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().createFromGeneratedBip39("fresh-pool",WalletManager::GenerateBip39Identity(12,""),"",activation);
        f.receive_address=use->Wallet().getNewAddress();
        ASSERT_FALSE(f.receive_address.empty());
    }
    const auto paid=f.MineToWallet();
    const int pre=NativePreEnrollmentReceive(f);
    ASSERT_EQ(f.f.db.deleteBlock(f.f.token,f.f.blocks[50].GetHash()),Status::Ok);
    NativeV3IndexScope v3(f,"v3-native-pool-fresh-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ASSERT_EQ(NativeState(f),WalletManager::NativeV3State::Complete);
    ExecutionContext request;request.daemon=&f.context;request.walletName="fresh-pool";
    (void)NativeIssueDownTo(request,WalletManager::kNativeV3ReceivePool-pre,4);
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ASSERT_EQ(NativeState(f),WalletManager::NativeV3State::Complete) << "the extension replayed from genesis";
    EXPECT_EQ(NativeReceiveRows(WalletService::AcquireWalletUse(f.wallet)->Wallet()),2*WalletManager::kNativeV3ReceivePool);
    ExpectNativeReceiptsCurrent(f,103);
    const auto balance=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(balance.isMember("error")) << balance.toStyledString();
    EXPECT_NEAR(balance["total"].asDouble(),double(paid)/1e8,1e-8);
    std::string grown;
    for(int i=0;i<5;++i) {
        const auto issued=NativeIssue(request);
        ASSERT_FALSE(issued.isMember("error")) << issued.toStyledString();
        grown=issued["address"].asString();
    }
    EXPECT_EQ(grown,NativeChainAddress(WalletService::AcquireWalletUse(f.wallet)->Wallet(),0,WalletManager::kNativeV3ReceivePool));
    f.receive_address=grown;
    const auto paid2=f.MineToWallet();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ExpectNativeReceiptsCurrent(f,104);
    const auto after=rpc_context_wallet_getbalance(request,din::obj());
    ASSERT_FALSE(after.isMember("error")) << after.toStyledString();
    EXPECT_NEAR(after["total"].asDouble(),double(paid+paid2)/1e8,1e-8);
}

// #939 phase 2: a process restart in the middle of an extension (after its
// commit, before coverage). The encrypted wallet reopens locked: reads say
// "unlock required", the older sealed generation still issues, the worker
// does not replay. After unlock the extension resumes to Complete.
TEST(WalletV3NativePool, ExtensionInterruptedByRestartResumesAfterUnlock) {
    CanonicalRecoveryFixture f(true,false);
    (void)f.MineToWallet();
    const int pre=NativePreEnrollmentReceive(f);
    NativeV3IndexScope v3(f,"v3-native-pool-restart-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    (void)NativeIssueDownTo(request,WalletManager::kNativeV3ReceivePool-pre,4);
    ASSERT_TRUE(NativeBeginExtension(f));
    RestartNativeWallet(f,v3);
    ASSERT_TRUE(WalletService::AcquireWalletUse(f.wallet)->Wallet().isLocked());
    EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Pending);
    const auto balance=rpc_context_wallet_getbalance(request,din::obj());
    EXPECT_EQ(balance["error_code"].asString(),"wallet_unlock_required") << balance.toStyledString();
    const auto during=NativeIssue(request);
    ASSERT_FALSE(during.isMember("error")) << during.toStyledString();
    EXPECT_EQ(during["address"].asString(),NativeChainAddress(WalletService::AcquireWalletUse(f.wallet)->Wallet(),0,
        WalletManager::kNativeV3ReceivePool-4));
    {
        RuntimeDeliveryWorker worker(f.f.service,f.wallet,
            RuntimeDeliveryWorker::Limits{1,std::chrono::milliseconds(20)});
        worker.Start();
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        while(worker.Snapshot().slices<3) {
            ASSERT_LT(std::chrono::steady_clock::now(),deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const auto report=worker.Snapshot();
        worker.Stop();
        EXPECT_EQ(report.wallet,RuntimeDeliveryWorker::WalletOutcome::Deferred);
        EXPECT_EQ(report.wallet_recovery_attempts,0u) << "a locked extending wallet must not replay";
    }
    EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Pending);
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet("canonical-fixture-pass",0);
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Complete);
    ExpectNativeReceiptsCurrent(f,102);
    EXPECT_EQ(NativeReceiveRows(WalletService::AcquireWalletUse(f.wallet)->Wallet()),2*WalletManager::kNativeV3ReceivePool);
    f.wallet->Stop();
}

// #939 phase 2: issuance in Complete, and an extension's claim that older
// generations stay issuable, both rest on a present ordinary receipt. Without
// it, Complete issuance refuses and no extension begins.
TEST(WalletV3NativePool, IssuanceAndExtensionRequireTheSealedReceipt) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    const int pre=NativePreEnrollmentReceive(f);
    NativeV3IndexScope v3(f,"v3-native-pool-receipt-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    (void)NativeIssueDownTo(request,WalletManager::kNativeV3ReceivePool-pre,4);
    const int issued_before=NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM native_v3_address_pool WHERE issued=1");
    ASSERT_EQ(sqlite3_exec(WalletService::AcquireWalletUse(f.wallet)->Wallet().getCurrentDatabase(),
        "UPDATE wallet_meta SET runtime_ordinary_receipt=NULL,runtime_ordinary_invalid=1 WHERE id=1",
        nullptr,nullptr,nullptr),SQLITE_OK);
    const auto refused=NativeIssue(request);
    EXPECT_EQ(refused["error_code"].asString(),"wallet_native_address_unavailable_on_v3") << refused.toStyledString();
    EXPECT_FALSE(refused.isMember("address"));
    EXPECT_THROW((void)NativeBeginExtension(f),std::exception);
    EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Complete);
    EXPECT_EQ(NativeReceiveRows(WalletService::AcquireWalletUse(f.wallet)->Wallet()),WalletManager::kNativeV3ReceivePool);
    EXPECT_EQ(NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
        "SELECT count(*) FROM native_v3_address_pool WHERE issued=1"),issued_before);
}

// #939 phase 2: the extension may retire only the index receipt over exactly
// the pre-extension domain. A receipt that names neither that domain nor the
// current one (here: its recorded script digest is altered) is refused by the
// retirement's own check, before any index or wallet commit; nothing is
// retired or sealed and the wallet stays fail-closed native Pending.
TEST(WalletV3NativePool, ExtensionRefusesIndexReceiptOverUnknownDomain) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    const int pre=NativePreEnrollmentReceive(f);
    NativeV3IndexScope v3(f,"v3-native-pool-unknown-domain-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    (void)NativeIssueDownTo(request,WalletManager::kNativeV3ReceivePool-pre,4);
    std::string identity;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        identity=use->Wallet().AcquireDatabaseLease()->EnsureDeliveryIdentity();
    }
    ASSERT_TRUE(NativeBeginExtension(f));
    // Alter the first byte of the recorded script digest, which follows the
    // receipt's magic, identity length and identity.
    const auto read_receipt=[&](int& invalidated) {
        sqlite3* db=nullptr;
        OrchardAdmissionFixture::Require(sqlite3_open(v3.path.string().c_str(),&db)==SQLITE_OK);
        sqlite3_busy_timeout(db,10000);
        sqlite3_stmt* q=nullptr;
        OrchardAdmissionFixture::Require(sqlite3_prepare_v2(db,
            "SELECT receipt,invalidated FROM wallet_index_receipts_v3",-1,&q,nullptr)==SQLITE_OK);
        OrchardAdmissionFixture::Require(sqlite3_step(q)==SQLITE_ROW);
        std::string bytes;
        if(sqlite3_column_type(q,0)==SQLITE_BLOB)
            bytes.assign(static_cast<const char*>(sqlite3_column_blob(q,0)),sqlite3_column_bytes(q,0));
        invalidated=sqlite3_column_int(q,1);
        OrchardAdmissionFixture::Require(sqlite3_step(q)==SQLITE_DONE);
        sqlite3_finalize(q);sqlite3_close(db);return bytes;
    };
    int invalidated=-1;
    auto tampered=read_receipt(invalidated);
    ASSERT_EQ(invalidated,0);
    const auto at=tampered.find(identity);
    ASSERT_EQ(at,8u) << "receipt framing: magic(6) + length(2) + identity";
    tampered[at+identity.size()]^=0x01;
    {
        sqlite3* db=nullptr;
        ASSERT_EQ(sqlite3_open(v3.path.string().c_str(),&db),SQLITE_OK);
        sqlite3_busy_timeout(db,10000);
        sqlite3_stmt* q=nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db,"UPDATE wallet_index_receipts_v3 SET receipt=?",-1,&q,nullptr),SQLITE_OK);
        sqlite3_bind_blob(q,1,tampered.data(),int(tampered.size()),SQLITE_TRANSIENT);
        ASSERT_EQ(sqlite3_step(q),SQLITE_DONE);
        ASSERT_EQ(sqlite3_changes(db),1);
        sqlite3_finalize(q);sqlite3_close(db);
    }
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto coverage=f.f.service->getRuntimeWalletCoverageV3(use->Wallet(),session,index->Index());
        ASSERT_TRUE(coverage.ok()) << static_cast<int>(coverage.status());
        int commits=0;
        std::string refused;
        try {
            RuntimeOrdinaryDelivery::ReconcileNativeTransparentCoverageV3(
                use->Wallet(),index->Index(),**coverage,[&](const auto& commit) {
                    auto selected=f.f.service->AcquireBlockIngressActivationLock();
                    ++commits;commit();
                });
        } catch(const std::exception& e) { refused=e.what(); }
        EXPECT_NE(refused.find("index receipt names an unknown domain"),std::string::npos)
            << "refused by: " << (refused.empty()?"(nothing: reconcile succeeded)":refused);
        EXPECT_EQ(commits,0) << "no index or ordinary commit may run";
    }
    EXPECT_EQ(read_receipt(invalidated),tampered) << "the receipt must not be retired or resealed";
    EXPECT_EQ(invalidated,0);
    EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Pending);
    EXPECT_FALSE(NativeOrdinarySealed(f));
    const auto balance=rpc_context_wallet_getbalance(request,din::obj());
    EXPECT_EQ(balance["error_code"].asString(),"wallet_balance_not_current") << balance.toStyledString();
    EXPECT_FALSE(balance.isMember("total"));
    EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),WalletService::CanonicalRecovery::Deferred);
    EXPECT_EQ(NativeState(f),WalletManager::NativeV3State::Pending);
    EXPECT_EQ(read_receipt(invalidated),tampered);
}

// #939 phase 2: a wallet enrolled before the pool table existed (phase 1)
// showed every pooled receive row in listaddresses. It issues nothing until
// its first extension adopts all of them as issued and derives fresh ones.
TEST(WalletV3NativePool, PrePoolEnrollmentAdoptsShownRowsAsIssued) {
    CanonicalRecoveryFixture f(false,false);
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-pool-adopt-index");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ASSERT_EQ(sqlite3_exec(WalletService::AcquireWalletUse(f.wallet)->Wallet().getCurrentDatabase(),
        "DROP TABLE native_v3_address_pool",nullptr,nullptr,nullptr),SQLITE_OK);
    ExpectNativeReceiptsCurrent(f,102);   // the pool table is outside the guarded domain
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    const auto waiting=NativeIssue(request);
    EXPECT_EQ(waiting["error_code"].asString(),"wallet_native_address_pool_extending") << waiting.toStyledString();
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ASSERT_EQ(NativeState(f),WalletManager::NativeV3State::Complete);
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(NativeTestCount(use->Wallet(),"SELECT count(*) FROM native_v3_address_pool "
            "WHERE chain=0 AND generation=0 AND issued=1"),WalletManager::kNativeV3ReceivePool);
        EXPECT_EQ(NativeTestCount(use->Wallet(),"SELECT count(*) FROM native_v3_address_pool "
            "WHERE chain=1 AND generation=0"),WalletManager::kNativeV3ReceivePool);
    }
    const auto issued=NativeIssue(request);
    ASSERT_FALSE(issued.isMember("error")) << issued.toStyledString();
    EXPECT_EQ(issued["address"].asString(),
        NativeChainAddress(WalletService::AcquireWalletUse(f.wallet)->Wallet(),0,WalletManager::kNativeV3ReceivePool));
    ExpectNativeReceiptsCurrent(f,102);
}

namespace {
// The node knows the headers of its own chain (it is in sync), or none yet.
void KnowOwnHeaders(CanonicalRecoveryFixture& f,bool known) {
    auto headers=std::make_shared<consensus::HeaderChainSelector>();
    for(int h=0;known && h<=int(f.f.service->GetActiveTip()->height);++h)
        OrchardAdmissionFixture::Require(headers->AddHeader(f.f.db.getHeader(f.f.db.getBlockHashByHeight(h).value()).value()));
    f.f.service->setHeaderChainSelector(headers);
    OrchardAdmissionFixture::Require(f.f.service->GetSyncSnapshot().IsConverged()==known);
}
double SpendableTotal(CanonicalRecoveryFixture& f) {
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    const auto balance=rpc_context_wallet_getbalance(request,din::obj());
    return balance.isMember("error")?-1:balance["total"].asDouble();
}
}
// Complete covers the wallet and the wallet index of its folder. When the chain
// data was deleted, the new index has never seen the wallet. Once the node is in
// sync and the wallet is unlocked, both are certified again, exactly once.
// Opening the wallet while the new chain is still short sets its height back,
// which takes its receipt too: that must not stop it.
TEST(WalletV3NativeRoute, ANewWalletIndexIsCertifiedAgainOnceInSync) {
    for(const bool legacy:{false,true})for(const bool set_back:{false,true}) {
        SCOPED_TRACE(std::string(legacy?"legacy wallet":"native wallet")+(set_back?", set back":""));
        const auto set_height_back=[&](CanonicalRecoveryFixture& f) {
            auto use=WalletService::AcquireWalletUse(f.wallet);
            use->Wallet().setBlockchainHeight(0);
            ASSERT_FALSE(RuntimeOrdinaryDelivery::ReadPlace(use->Wallet(),f.Session()));
        };
        CanonicalRecoveryFixture f(true,legacy);
        if(legacy){(void)f.PrepareFundedHistoricalWallet();f.DowngradeToPreIdentityTransparentWallet();}
        (void)f.MineToWallet();
        const auto state=[&]{return WalletService::AcquireWalletUse(f.wallet)->Wallet().AcquireDatabaseLease()->TypedTransparentState();};
        double had=0;
        {
            NativeV3IndexScope old_index(f,"v3-index-of-the-old-chain-data");
            std::string error;
            ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
                WalletService::CanonicalRecovery::AppliedPrefix) << error;
            ASSERT_EQ(state(),WalletManager::LegacyTransparentState::Complete);
            ExpectNativeReceiptsCurrent(f,102);
            had=SpendableTotal(f);ASSERT_GT(had,0);
        }
        if(set_back)ASSERT_NO_FATAL_FAILURE(set_height_back(f));
        NativeV3IndexScope new_index(f,"v3-index-of-the-new-chain-data");
        KnowOwnHeaders(f,false);
        EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(),WalletService::CanonicalRecovery::Deferred);
        EXPECT_EQ(state(),WalletManager::LegacyTransparentState::Complete) << "a node that still downloads replays nothing";
        KnowOwnHeaders(f,true);
        {auto use=WalletService::AcquireWalletUse(f.wallet);use->Wallet().lockWallet();}
        EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(),WalletService::CanonicalRecovery::Deferred);
        EXPECT_EQ(state(),WalletManager::LegacyTransparentState::Complete) << "the replay needs the unlocked wallet";
        {auto use=WalletService::AcquireWalletUse(f.wallet);use->Wallet().unlockWallet("canonical-fixture-pass",0);}
        std::string error;
        EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
        EXPECT_EQ(state(),WalletManager::LegacyTransparentState::Complete);
        ExpectNativeReceiptsCurrent(f,102);
        EXPECT_NEAR(SpendableTotal(f),had,1e-8);
        // The next block is an ordinary delivery on top of it.
        (void)f.MineToWallet();
        ASSERT_NE(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::Deferred) << error;
        ExpectNativeReceiptsCurrent(f,103);
        EXPECT_GT(SpendableTotal(f),had);
        if(set_back) {  // The same with an index that has the wallet.
            had=SpendableTotal(f);
            ASSERT_NO_FATAL_FAILURE(set_height_back(f));
            if(!legacy) {  // An attempt that finds the index busy is not the one that counts.
                sqlite3* other=nullptr;
                ASSERT_EQ(sqlite3_open_v2(new_index.path.string().c_str(),&other,SQLITE_OPEN_READWRITE,nullptr),SQLITE_OK);
                ASSERT_EQ(sqlite3_exec(other,"BEGIN IMMEDIATE",nullptr,nullptr,nullptr),SQLITE_OK);
                EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(),WalletService::CanonicalRecovery::Deferred);
                EXPECT_EQ(state(),WalletManager::LegacyTransparentState::Complete);
                ASSERT_EQ(sqlite3_exec(other,"ROLLBACK",nullptr,nullptr,nullptr),SQLITE_OK);
                ASSERT_EQ(sqlite3_close(other),SQLITE_OK);
            }
            EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
                WalletService::CanonicalRecovery::AppliedPrefix) << error;
            ExpectNativeReceiptsCurrent(f,103);
            EXPECT_NEAR(SpendableTotal(f),had,1e-8);
        }
        f.wallet->Stop();
    }
}

// The wallet file is an older copy, from before the wallet was certified on this
// index or from soon after. The index has its coins, also on addresses that the
// copy never gave out, and the store of its quantum-safe keys is newer too. The
// wallet has no password, so no unlock brings those keys back. It takes all of
// them back by itself and is certified again.
TEST(WalletV3NativeRoute, AnOlderFileThanItsIndexIsCertifiedAgain) {
    enum class Kind { NativeBefore,NativeAfter,NativeLow,Legacy,LegacyWithoutIdentity };
    for(const auto kind:{Kind::NativeBefore,Kind::NativeAfter,Kind::NativeLow,Kind::Legacy,Kind::LegacyWithoutIdentity}) {
        SCOPED_TRACE(int(kind));
        const bool native=kind<Kind::Legacy;
        CanonicalRecoveryFixture f(false,!native);
        if(!native){(void)f.PrepareFundedHistoricalWallet();f.DowngradeToPreIdentityTransparentWallet();}
        (void)f.MineToWallet();
        NativeV3IndexScope v3(f,"v3-index-newer-than-the-file");
        KnowOwnHeaders(f,true);
        const auto older=f.f.path/"older.wallet";std::filesystem::path file;
        const auto state=[&]{return WalletService::AcquireWalletUse(f.wallet)->Wallet().AcquireDatabaseLease()->TypedTransparentState();};
        const auto older_missing=[&]{return !std::filesystem::exists(older);};
        const auto copy=[&](WalletManager::LegacyTransparentState expected) {
            ASSERT_EQ(state(),expected);
            auto use=WalletService::AcquireWalletUse(f.wallet);auto lease=use->Wallet().AcquireDatabaseLease();
            if(kind==Kind::Legacy)(void)lease->EnsureDeliveryIdentity();
            file=sqlite3_db_filename(lease->Database(),"main");
            ASSERT_EQ(sqlite3_exec(lease->Database(),("VACUUM INTO '"+older.string()+"'").c_str(),nullptr,nullptr,nullptr),SQLITE_OK);
        };
        if(kind!=Kind::NativeAfter && kind!=Kind::NativeLow)ASSERT_NO_FATAL_FAILURE(copy(WalletManager::LegacyTransparentState::Absent));
        std::string error;
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
        if(kind==Kind::NativeAfter)ASSERT_NO_FATAL_FAILURE(copy(WalletManager::LegacyTransparentState::Complete));
        if(native) {  // On to addresses that the certification alone does not prepare.
            ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
            // A coin on an unknown quantum-safe address brings those keys back on another way.
            std::vector<std::pair<const char*,int>> rounds{{"taproot",16}};  // So many leave too few.
            if(kind==Kind::NativeAfter)rounds.push_back({"p2mr",16});
            if(kind==Kind::NativeLow)rounds.push_back({"taproot",12});
            for(const auto& [type,issues]:rounds) {
                const auto count=[&,type=type]{return NativeTestCount(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
                    std::string("SELECT count(*) FROM watch_scripts WHERE path LIKE '")+(type[0]=='t'?"m/86''/%":"m/88''/%")+"'");};
                const int before=count();
                for(int i=0;i<issues;++i)ASSERT_FALSE(NativeIssue(request,type).isMember("error"));
                // This copy also has to get new addresses made, but its history comes first.
                if(kind==Kind::NativeLow && older_missing())
                    ASSERT_NO_FATAL_FAILURE(copy(WalletManager::LegacyTransparentState::Complete));
                ASSERT_NE(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
                    WalletService::CanonicalRecovery::Deferred) << error;
                ASSERT_GT(count(),before) << type;
                din::Json issued;
                for(int i=0;i<8;++i){issued=NativeIssue(request,type);ASSERT_FALSE(issued.isMember("error"))<<issued.toStyledString();}
                f.receive_address=issued["address"].asString();
                (void)f.MineToWallet();
            }
        }
        (void)f.MineToWallet();
        const uint32_t height=f.f.service->GetActiveTip()->height;
        ASSERT_NE(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::Deferred) << error;
        ExpectNativeReceiptsCurrent(f,height);
        const double had=SpendableTotal(f);ASSERT_GT(had,0);

        f.wallet->Stop();
        for(const char* rest:{"-wal","-shm"})std::filesystem::remove(file.string()+rest);
        std::filesystem::copy_file(older,file,std::filesystem::copy_options::overwrite_existing);
        RestartNativeWallet(f,v3);
        for(int i=0;i<8 && SpendableTotal(f)!=had;++i)(void)f.wallet->RecoverActiveWalletFromCanonicalSource(&error);
        ASSERT_EQ(state(),WalletManager::LegacyTransparentState::Complete) << error;
        ExpectNativeReceiptsCurrent(f,height);
        EXPECT_NEAR(SpendableTotal(f),had,1e-8);
        (void)f.MineToWallet();
        ASSERT_NE(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::Deferred) << error;
        ExpectNativeReceiptsCurrent(f,height+1);
        EXPECT_GT(SpendableTotal(f),had);
        f.wallet->Stop();
    }
}

// A copied wallet arrives Pending, with the receipt of the folder it came from.
// That folder may have recorded the same chain differently (a chain switch in
// its past). The receipt is then as good as none; a damaged one still refuses.
TEST(WalletV3NativeRoute, AReceiptOfAnotherRecordDoesNotStopTheReplay) {
    for(const bool legacy:{false,true}) {
        SCOPED_TRACE(legacy?"legacy wallet":"native wallet");
        CanonicalRecoveryFixture f(false,legacy);
        if(legacy){(void)f.PrepareFundedHistoricalWallet();f.DowngradeToPreIdentityTransparentWallet();}
        (void)f.MineToWallet();
        std::string receipt;double had=0;
        {
            NativeV3IndexScope source(f,"v3-index-of-the-source");
            ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(),WalletService::CanonicalRecovery::AppliedPrefix);
            receipt=NativeTestText(WalletService::AcquireWalletUse(f.wallet)->Wallet(),
                "SELECT hex(runtime_ordinary_receipt) FROM wallet_meta WHERE id=1");
            had=SpendableTotal(f);ASSERT_GT(had,0);
        }
        std::string bytes;
        for(size_t i=0;i+1<receipt.size();i+=2)bytes.push_back(char(std::stoul(receipt.substr(i,2),nullptr,16)));
        // The digest of its place in the record comes before two heights, two
        // block hashes and the checksum.
        ASSERT_GT(bytes.size(),32u+72u+32u);
        const auto digest_end=bytes.size()-32-72;
        const auto cursor=RuntimeOrdinaryDelivery::ReadForWallet(
            WalletService::AcquireWalletUse(f.wallet)->Wallet(),f.Session())->cursor;
        ASSERT_EQ(std::memcmp(bytes.data()+digest_end-32,cursor.digest.begin(),32),0);
        bytes[digest_end-1]^=1;
        const auto arrive=[&](bool sound) {
            auto copy=bytes;
            if(sound) {
                uint256 sum;crypto::CSHA256().Write(copy.substr(0,copy.size()-32)).Finalize(sum.data);
                std::memcpy(copy.data()+copy.size()-32,sum.data,32);
            }
            auto use=WalletService::AcquireWalletUse(f.wallet);auto lease=use->Wallet().AcquireDatabaseLease();
            sqlite3_stmt* q=nullptr;
            OrchardAdmissionFixture::Require(sqlite3_prepare_v2(lease->Database(),(std::string("UPDATE wallet_meta SET ")+
                (legacy?"runtime_legacy_transparent_state_v1":"runtime_native_v3_state_v1")+
                "='pending',runtime_ordinary_invalid=0,runtime_ordinary_receipt=? WHERE id=1").c_str(),-1,&q,nullptr)==SQLITE_OK);
            sqlite3_bind_blob(q,1,copy.data(),int(copy.size()),SQLITE_TRANSIENT);
            const int rc=sqlite3_step(q);sqlite3_finalize(q);
            OrchardAdmissionFixture::Require(rc==SQLITE_DONE);
        };
        NativeV3IndexScope target(f,"v3-index-of-the-target");
        arrive(false);
        EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(),WalletService::CanonicalRecovery::Deferred);
        arrive(true);
        std::string error;
        EXPECT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
        ExpectNativeReceiptsCurrent(f,102);
        EXPECT_NEAR(SpendableTotal(f),had,1e-8);
        f.wallet->Stop();
    }
}

} // namespace dinero


// A stale old wallet: it still shows unspent a coin the chain spent at or
// below the tip (the same keys were used elsewhere after the old node
// stopped). The coin is on the chain, so this is not a refusal: the
// reconcile records the chain's spend and the wallet completes.
TEST(WalletV3RecoveryRoute, StaleUnspentRowTakesTheChainsSpend) {
    CanonicalRecoveryFixture f(false,true);
    (void)f.PrepareFundedHistoricalWallet();
    f.DowngradeToPreIdentityTransparentWallet();
    const auto receiver=orchard::WalletKeys::FromSeed(std::array<uint8_t,64>{53},0);
    const auto shield=f.ShieldHistoricalWalletCoin(receiver);
    const auto spender=shield.GetTxid().AsUint256().GetHex();
    (void)f.Mine(shield);
    (void)f.MineToWallet();
    ASSERT_EQ(f.f.service->GetActiveTip()->height,103u);
    const auto spent_txid=f.f.blocks.at(101).vtx.at(1).GetTxid().AsUint256().GetHex();
    NativeV3IndexScope scope(f,"v3-stale-unspent-index");
    LegacyWalletSql(f,"UPDATE utxos SET is_spent=0,spent_txid=NULL,spent_height=NULL "
        "WHERE txid='"+spent_txid+"' AND vout=0");
    LegacyWalletSql(f,"DELETE FROM transactions WHERE txid='"+spender+"'");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_EQ(LegacyStateOf(f),WalletManager::LegacyTransparentState::Complete);
    EXPECT_FALSE(LegacyBalanceReply(f).isMember("error_code"));
    auto use=WalletService::AcquireWalletUse(f.wallet);
    auto lease=use->Wallet().AcquireDatabaseLease();
    sqlite3_stmt* row=nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(lease->Database(),
        "SELECT is_spent,spent_txid,spent_height FROM utxos WHERE txid=? AND vout=0",-1,&row,nullptr),SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(row,1,spent_txid.c_str(),-1,SQLITE_TRANSIENT),SQLITE_OK);
    ASSERT_EQ(sqlite3_step(row),SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(row,0),1);
    EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(row,1)),spender.c_str());
    EXPECT_EQ(sqlite3_column_int(row,2),102);
    sqlite3_finalize(row);
}
