#pragma once
// v8.2.4 (#939 follow-up): Orchard spends for native wallets on a full-archive
// v3 node. Included after orchard_service_proofs_checks.h (ServiceProofTerminal)
// and wallet_v3_recovery_route_checks.h (NativeV3IndexScope). Orchard-origin only.

namespace dinero {

// A native-complete wallet on v3 spends a delivered Orchard note through the
// real RPC route: queue -> proof -> finish (authorize at the v3 source, commit
// Ready, admit to the mempool) -> mine -> v3 delivery. The account's balance
// drops by exactly the unshielded amount plus fee, the transparent receipts
// stay certified, and the native class is untouched.
TEST(WalletV3NativeOrchardSpend, NativeWalletSpendsDeliveredNoteOnV3) {
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f,"v3-native-orchard-spend-index");
    VerifyCatalogReuse verify_reuse;
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    f.context.tx_ingress=f.f.ingress.get();
    auto ctx=f.RequestContext();
    const auto created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    const auto [body,bundle]=f.Shield(f.AccountKeys());(void)bundle;
    (void)f.Mine(body);
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    ASSERT_EQ(f.Account().account.Scan().BalanceUna(),500000u);

    // Unshield 100000 to an external transparent script, fee 10000.
    const std::vector<uint8_t> program(32,0x5a);
    din::Json request,output;
    request["account"]=Json::UInt64(3);
    request["expected_revision"]=Json::UInt64(f.Account().revision);
    std::vector<uint8_t> id(32);id[0]=0x91;
    request["request_id"]=util::hex(id);
    request["fee_una"]=Json::UInt64(10000);
    request["payments"]=din::arr();request["outputs"]=din::arr();
    output["address"]=bech32::Encode("rdin",1,program,bech32::Encoding::BECH32M);
    output["amount_una"]=Json::UInt64(100000);
    request["outputs"].append(output);
    const auto queued=rpc_context_wallet_orchard_queuespend(ctx,request);
    ASSERT_FALSE(queued.isMember("error")) << queued.toStyledString();
    EXPECT_EQ(queued["durable_state"].asString(),"reserved");
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        orchard::Hash op{};std::copy(id.begin(),id.end(),op.begin());
        ASSERT_EQ(ServiceProofTerminal(use->OrchardProofs(),op),
            wallet::OrchardProofJobs::State::Succeeded);
    }
    din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=request["request_id"];
    const auto finished=rpc_context_wallet_orchard_finishspend(ctx,finish);
    ASSERT_FALSE(finished.isMember("error")) << finished.toStyledString();
    EXPECT_TRUE(finished["admitted"].asBool()) << finished.toStyledString();
    const auto txid=uint256::FromHexUnsafe(finished["txid"].asString());
    const auto pooled=f.f.ingress->mempool().getMempoolEntry(txid);
    ASSERT_TRUE(bool(pooled));
    // v8.2.7: the queue-time price of a 2-action unshield with one transparent
    // output is the admitted transaction's exact size.
    std::vector<uint8_t> script{0x51,0x20};script.insert(script.end(),program.begin(),program.end());
    EXPECT_EQ(pooled->tx.GetVirtualSize(),
        orchard::InputlessEnvelopeBytes({{100000,script}},10000,2));
    ASSERT_TRUE(f.Mine(pooled->tx));
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_EQ(f.Account().account.Scan().BalanceUna(),390000u);
    const auto transparent=rpc_context_wallet_getbalance(ctx,din::obj());
    EXPECT_FALSE(transparent.isMember("error")) << transparent.toStyledString();
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->NativeV3TransparentState(),
        WalletManager::NativeV3State::Complete);
    EXPECT_FALSE(HasLegacyStateColumn(use->Wallet()));
    f.context.tx_ingress=nullptr;
}

// Round trip on v3: unshield to the wallet's own pooled Taproot address, see
// the coin through the transparent v3 receipt, then shield it back into the
// Orchard account. Selection reads only receipt-certified coins; the shield's
// transparent change must not invalidate or escape the sealed receipt domain.
TEST(WalletV3NativeOrchardSpend, NativeWalletRoundTripsUnshieldAndShieldOnV3) {
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f,"v3-native-shield-index");
    VerifyCatalogReuse verify_reuse;
    std::string error;
    const auto deliver=[&]{
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
    };
    deliver();
    f.context.tx_ingress=f.f.ingress.get();
    auto ctx=f.RequestContext();
    const auto created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    const auto [body,bundle]=f.Shield(f.AccountKeys());(void)bundle;
    (void)f.Mine(body);
    deliver();
    const auto own=rpc_context_wallet_getnewaddress(ctx,din::obj());
    ASSERT_FALSE(own.isMember("error")) << own.toStyledString();
    const auto own_address=own.isMember("address")?own["address"].asString():own.asString();
    const auto run=[&](bool shield,uint8_t tag,const din::Json& recipient){
        din::Json request;
        request["account"]=Json::UInt64(3);
        request["expected_revision"]=Json::UInt64(f.Account().revision);
        std::vector<uint8_t> id(32);id[0]=tag;request["request_id"]=util::hex(id);
        request["fee_una"]=Json::UInt64(10000);request["payments"]=din::arr();
        if(shield)request["payments"].append(recipient);
        else{request["outputs"]=din::arr();request["outputs"].append(recipient);}
        const auto queued=shield?rpc_context_wallet_orchard_queueshield(ctx,request)
                                :rpc_context_wallet_orchard_queuespend(ctx,request);
        EXPECT_FALSE(queued.isMember("error")) << queued.toStyledString();
        if(queued.isMember("error"))return false;
        {
            auto use=WalletService::AcquireWalletUse(f.wallet);
            orchard::Hash op{};std::copy(id.begin(),id.end(),op.begin());
            EXPECT_EQ(ServiceProofTerminal(use->OrchardProofs(),op),wallet::OrchardProofJobs::State::Succeeded);
        }
        din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=request["request_id"];
        const auto finished=shield?rpc_context_wallet_orchard_finishshield(ctx,shield?request:finish)
                                  :rpc_context_wallet_orchard_finishspend(ctx,finish);
        EXPECT_FALSE(finished.isMember("error")) << finished.toStyledString();
        EXPECT_TRUE(finished["admitted"].asBool()) << finished.toStyledString();
        if(!finished["admitted"].asBool())return false;
        const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(finished["txid"].asString()));
        EXPECT_TRUE(bool(pooled));if(!pooled)return false;
        EXPECT_TRUE(f.Mine(pooled->tx));
        return true;
    };
    din::Json out;out["address"]=own_address;out["amount_una"]=Json::UInt64(100000);
    ASSERT_TRUE(run(false,0x93,out));
    deliver();
    EXPECT_EQ(f.Account().account.Scan().BalanceUna(),390000u);
    const auto funded=rpc_context_wallet_getbalance(ctx,din::obj());
    ASSERT_FALSE(funded.isMember("error")) << funded.toStyledString();
    EXPECT_NEAR(funded["spendable"].asDouble()*1e8,100000.0,0.5) << funded.toStyledString();
    const auto address_rows=[&]{auto use=WalletService::AcquireWalletUse(f.wallet);
        return NativeTestCount(use->Wallet(),"SELECT count(*) FROM addresses");};
    const auto rows_before=address_rows();
    din::Json pay;pay["address"]=created["address"];pay["amount_una"]=Json::UInt64(20000);
    ASSERT_TRUE(run(true,0x94,pay));
    // The shield's 70000 change went to a pooled change row: nothing derived.
    EXPECT_EQ(address_rows(),rows_before);
    deliver();
    EXPECT_EQ(f.Account().account.Scan().BalanceUna(),410000u);
    const auto after=rpc_context_wallet_getbalance(ctx,din::obj());
    ASSERT_FALSE(after.isMember("error")) << after.toStyledString();
    EXPECT_NEAR(after["spendable"].asDouble()*1e8,70000.0,0.5) << after.toStyledString();
    // A reorg un-confirms the wallet's own confirmed shield (the owner's Hotel
    // wallet holds exactly such a shield): delivery rewinds through it, and
    // every reuse of a remembered catalog is also restored and compared
    // (VerifyCatalogReuse above).
    // An idle pass first, so the reorg meets an armed idle skip: the moved
    // head must bring the complete pass (and its reconcile) back.
    const auto skipped=RuntimeWalletRecovery::IdleCatalogPassesSkipped();
    deliver();
    EXPECT_EQ(RuntimeWalletRecovery::IdleCatalogPassesSkipped(),skipped+1) << "idle pass was not skipped";
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,f.f.service->GetActiveTip()));
    deliver();
    EXPECT_EQ(RuntimeWalletRecovery::IdleCatalogPassesSkipped(),skipped+1) << "reorg pass was skipped";
    EXPECT_EQ(f.Account().account.Scan().BalanceUna(),390000u) << "un-confirmed shield still counted";
    EXPECT_EQ(f.Account().account.Delivery().sequence,NativeOrchardHead(f));
    auto use=WalletService::AcquireWalletUse(f.wallet);
    EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->NativeV3TransparentState(),
        WalletManager::NativeV3State::Complete);
    f.context.tx_ingress=nullptr;
}

// A confirmed shield stays in every later revision's operation queue, so one
// catalog capture meets it once per retained parent. Its history row is the
// same row in the same transaction each time: one capture checks it once.
TEST(WalletV3NativeOrchardSpend, CaptureChecksAShieldHistoryOncePerCapture) {
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f,"v3-native-shield-history-once-index");
    std::string error;
    const auto deliver=[&]{
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
    };
    deliver();
    f.context.tx_ingress=f.f.ingress.get();
    auto ctx=f.RequestContext();
    const auto created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    const auto [body,bundle]=f.Shield(f.AccountKeys());(void)bundle;
    (void)f.Mine(body);
    deliver();
    const auto own=rpc_context_wallet_getnewaddress(ctx,din::obj());
    ASSERT_FALSE(own.isMember("error")) << own.toStyledString();
    const auto own_address=own.isMember("address")?own["address"].asString():own.asString();
    const auto run=[&](bool shield,uint8_t tag,const din::Json& recipient){
        din::Json request;
        request["account"]=Json::UInt64(3);
        request["expected_revision"]=Json::UInt64(f.Account().revision);
        std::vector<uint8_t> id(32);id[0]=tag;request["request_id"]=util::hex(id);
        request["fee_una"]=Json::UInt64(10000);request["payments"]=din::arr();
        if(shield)request["payments"].append(recipient);
        else{request["outputs"]=din::arr();request["outputs"].append(recipient);}
        const auto queued=shield?rpc_context_wallet_orchard_queueshield(ctx,request)
                                :rpc_context_wallet_orchard_queuespend(ctx,request);
        EXPECT_FALSE(queued.isMember("error")) << queued.toStyledString();
        if(queued.isMember("error"))return false;
        {
            auto use=WalletService::AcquireWalletUse(f.wallet);
            orchard::Hash op{};std::copy(id.begin(),id.end(),op.begin());
            EXPECT_EQ(ServiceProofTerminal(use->OrchardProofs(),op),wallet::OrchardProofJobs::State::Succeeded);
        }
        din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=request["request_id"];
        const auto finished=shield?rpc_context_wallet_orchard_finishshield(ctx,request)
                                  :rpc_context_wallet_orchard_finishspend(ctx,finish);
        EXPECT_TRUE(finished["admitted"].asBool()) << finished.toStyledString();
        if(!finished["admitted"].asBool())return false;
        const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(finished["txid"].asString()));
        EXPECT_TRUE(bool(pooled));if(!pooled)return false;
        EXPECT_TRUE(f.Mine(pooled->tx));
        return true;
    };
    din::Json out;out["address"]=own_address;out["amount_una"]=Json::UInt64(100000);
    ASSERT_TRUE(run(false,0x95,out));
    deliver();
    din::Json pay;pay["address"]=created["address"];pay["amount_una"]=Json::UInt64(20000);
    ASSERT_TRUE(run(true,0x96,pay));
    deliver();
    ASSERT_EQ(f.Account().account.Scan().BalanceUna(),410000u);
    // Each delivered block leaves one more retained parent carrying the shield.
    constexpr int kBlocks=8;
    for(int i=0;i<kBlocks;++i){(void)f.MineEmpty();deliver();}
    // Force the complete pass at the head (no idle skip) and count.
    RuntimeWalletRecovery::SetIdleCatalogFullPassIntervalForTest(std::chrono::milliseconds(0));
    const auto captures=wallet::OrchardAccountDelivery::CatalogCaptures();
    const auto checks=WalletManager::DatabaseLease::ShieldHistoryValidations();
    deliver();
    RuntimeWalletRecovery::SetIdleCatalogFullPassIntervalForTest(std::chrono::milliseconds(60000));
    const auto captured=wallet::OrchardAccountDelivery::CatalogCaptures()-captures;
    const auto checked=WalletManager::DatabaseLease::ShieldHistoryValidations()-checks;
    ASSERT_GT(captured,0u) << "the forced pass captured nothing";
    EXPECT_EQ(checked,captured) << "one shield history row checked " << checked << " times in "
        << captured << " captures";
    EXPECT_EQ(f.Account().account.Delivery().sequence,NativeOrchardHead(f));
    f.context.tx_ingress=nullptr;
}

TEST(WalletV3NativeOrchardSpend, ColdRestoreReadsEachParentLinkOnce) {
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f,"v3-native-cold-restore-links-index");
    std::string error;
    const auto deliver=[&]{
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
    };
    deliver();
    f.context.tx_ingress=f.f.ingress.get();
    auto ctx=f.RequestContext();
    const auto created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    const auto [body,bundle]=f.Shield(f.AccountKeys());(void)bundle;
    (void)f.Mine(body);
    deliver();
    const auto own=rpc_context_wallet_getnewaddress(ctx,din::obj());
    ASSERT_FALSE(own.isMember("error")) << own.toStyledString();
    const auto own_address=own.isMember("address")?own["address"].asString():own.asString();
    const auto run=[&](bool shield,uint8_t tag,const din::Json& recipient){
        din::Json request;
        request["account"]=Json::UInt64(3);
        request["expected_revision"]=Json::UInt64(f.Account().revision);
        std::vector<uint8_t> id(32);id[0]=tag;request["request_id"]=util::hex(id);
        request["fee_una"]=Json::UInt64(10000);request["payments"]=din::arr();
        if(shield)request["payments"].append(recipient);
        else{request["outputs"]=din::arr();request["outputs"].append(recipient);}
        const auto queued=shield?rpc_context_wallet_orchard_queueshield(ctx,request)
                                :rpc_context_wallet_orchard_queuespend(ctx,request);
        EXPECT_FALSE(queued.isMember("error")) << queued.toStyledString();
        if(queued.isMember("error"))return false;
        {
            auto use=WalletService::AcquireWalletUse(f.wallet);
            orchard::Hash op{};std::copy(id.begin(),id.end(),op.begin());
            EXPECT_EQ(ServiceProofTerminal(use->OrchardProofs(),op),wallet::OrchardProofJobs::State::Succeeded);
        }
        din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=request["request_id"];
        const auto finished=shield?rpc_context_wallet_orchard_finishshield(ctx,request)
                                  :rpc_context_wallet_orchard_finishspend(ctx,finish);
        EXPECT_TRUE(finished["admitted"].asBool()) << finished.toStyledString();
        if(!finished["admitted"].asBool())return false;
        const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(finished["txid"].asString()));
        EXPECT_TRUE(bool(pooled));if(!pooled)return false;
        EXPECT_TRUE(f.Mine(pooled->tx));
        return true;
    };
    din::Json out;out["address"]=own_address;out["amount_una"]=Json::UInt64(100000);
    ASSERT_TRUE(run(false,0x95,out));
    deliver();
    din::Json pay;pay["address"]=created["address"];pay["amount_una"]=Json::UInt64(20000);
    ASSERT_TRUE(run(true,0x96,pay));
    deliver();
    ASSERT_EQ(f.Account().account.Scan().BalanceUna(),410000u);
    // Many retained revisions, each restored at its own tip: every lookup walks
    // back from that tip. Force one restore (no remembered catalog) and count
    // block nodes read from the replay store. The view's links may already be
    // warm here; the check is that reads no longer grow as lookups x depth.
    constexpr int kBlocks=40;
    for(int i=0;i<kBlocks;++i){(void)f.MineEmpty();deliver();}
    wallet::OrchardAccountDelivery::ForgetCatalogRecovery();
    RuntimeWalletRecovery::SetIdleCatalogFullPassIntervalForTest(std::chrono::milliseconds(0));
    const auto restores=wallet::OrchardAccountDelivery::CatalogRecoveryRestores();
    const auto reads=RuntimeAccountReplay::NodeReads();
    deliver();
    RuntimeWalletRecovery::SetIdleCatalogFullPassIntervalForTest(std::chrono::milliseconds(60000));
    const auto restored=wallet::OrchardAccountDelivery::CatalogRecoveryRestores()-restores;
    const auto read=RuntimeAccountReplay::NodeReads()-reads;
    const auto height=f.Account().account.Scan().Checkpoint().height;
    ASSERT_GT(restored,0u) << "nothing was restored";
    // Each block's parent link is read from the store at most once per view;
    // the rest is about one node per lookup. Walking every lookup down from
    // its tip read ~6,400 nodes here (44 per block), growing with depth.
    EXPECT_EQ(restored,1u);
    EXPECT_LE(read,4*uint64_t(height)) << read << " node reads for a restore over a chain of height " << height;
    EXPECT_EQ(f.Account().account.Delivery().sequence,NativeOrchardHead(f));
    f.context.tx_ingress=nullptr;
}

// One shield that pays the account three separate notes, from the fixture's
// funded coin (the same coin and signing as OrchardCycleFixture::Shield).
MempoolTransaction ShieldThreeNotes(OrchardCreationFixture& f,const orchard::WalletKeys& receiver,uint64_t each) {
    const OutPoint point(f.f.blocks[1].vtx.front().GetTxid(),0);
    const auto& coin=f.f.replay->ProvenUtxos().at(point);
    orchard::EnvelopeInput input{};
    std::copy(point.txid.AsUint256().begin(),point.txid.AsUint256().end(),input.txid_wire.begin());
    input.output_index=0;input.sequence=UINT32_MAX;
    constexpr uint64_t fee=100000;
    const std::vector<orchard::TransparentOutput> outputs{{coin.value.GetUna()-fee-3*each,f.f.script}};
    std::vector<orchard::WalletPayment> payments;
    for(int i=0;i<3;++i)payments.push_back({each,receiver.Receiver(orchard::WalletScope::External,{}),{}});
    const std::vector<orchard::ResolvedInput> inputs{{input.txid_wire,0,input.sequence,coin.value.GetUna(),f.f.script}};
    const auto bundle=orchard::WalletBundlePlan::PrepareShield(receiver,payments)
        .Prove(orchard::SigningContext::Create(f.Domain(),0,inputs,outputs,fee));
    const auto draft=orchard::TransactionEnvelope::Create(0,{input},outputs,fee,bundle.Bytes());
    FirstBoundaryView view(*f.f.replay);
    const auto snapshot=consensus::OrchardCoinSnapshot::ResolveUnderChainstateLock(draft,view);
    const auto digest=consensus::OrchardTransparentSigningDigest(snapshot,f.Domain(),0);
    std::unique_ptr<secp256k1_context,decltype(&secp256k1_context_destroy)> signing(
        secp256k1_context_create(SECP256K1_CONTEXT_NONE),secp256k1_context_destroy);
    secp256k1_keypair pair;OrchardAdmissionFixture::Require(secp256k1_keypair_create(signing.get(),&pair,f.f.secret.data()));
    std::vector<uint8_t> signature(64);orchard::Hash aux{};
    OrchardAdmissionFixture::Require(secp256k1_schnorrsig_sign32(signing.get(),signature.data(),digest.data(),&pair,aux.data()));
    input.witness={signature};
    return MempoolTransaction::FromOrchard(orchard::TransactionEnvelope::Create(0,{input},outputs,fee,bundle.Bytes()));
}

// v8.2.7 fee floor: a private send that needs three notes has three actions
// (about 12.4 kvB), so the 10,000 una fee every client sends today is below
// the mempool's 1 una/vB floor for it. Before this fix the operation was
// signed, admission refused it ("Orchard fee rate below minimum"), every
// retry resubmitted the same bytes, and all 450,000 una stayed reserved with
// no way to release them. Now the queue refuses it first, with the exact fee
// it needs, and leaves nothing behind; that fee is then admitted.
TEST(WalletV3NativeOrchardSpend, ThreeNoteSendBelowFeeFloorRefusedBeforeReserving) {
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f,"v3-native-orchard-fee-floor-index");
    std::string error;
    const auto deliver=[&]{
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
    };
    deliver();
    f.context.tx_ingress=f.f.ingress.get();
    auto ctx=f.RequestContext();
    const auto created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    (void)f.Mine(ShieldThreeNotes(f,f.AccountKeys(),150000));
    deliver();
    ASSERT_EQ(f.Account().account.Scan().BalanceUna(),450000u);
    ASSERT_EQ(f.f.ingress->mempool().getMinFeeRate(),1.0);

    const auto spend=[&](uint8_t tag,uint64_t fee){
        din::Json request,pay;
        request["account"]=Json::UInt64(3);
        request["expected_revision"]=Json::UInt64(f.Account().revision);
        std::vector<uint8_t> id(32);id[0]=tag;request["request_id"]=util::hex(id);
        request["fee_una"]=Json::UInt64(fee);
        request["payments"]=din::arr();request["outputs"]=din::arr();
        pay["address"]=created["address"];pay["amount_una"]=Json::UInt64(400000);
        request["payments"].append(pay);
        return std::pair{request,rpc_context_wallet_orchard_queuespend(ctx,request)};
    };
    const auto nothing_left=[&](const char* when){
        const auto balance=rpc_context_wallet_orchard_getbalance(ctx,OrchardOperationListRequest());
        EXPECT_EQ(balance["reserved_confirmed_una"].asUInt64(),0u) << when << balance.toStyledString();
        EXPECT_EQ(balance["unreserved_confirmed_una"].asUInt64(),450000u) << when;
        const auto listed=rpc_context_wallet_orchard_listoperations(ctx,OrchardOperationListRequest());
        ASSERT_TRUE(listed["operations"].isArray()) << when << listed.toStyledString();
        EXPECT_TRUE(listed["operations"].empty()) << when << listed.toStyledString();
    };
    const auto [low_request,low]=spend(0xa7,10000);(void)low_request;
    ASSERT_TRUE(low.isMember("error")) << low.toStyledString();
    EXPECT_EQ(low["error_code"].asString(),"fee_below_minimum") << low.toStyledString();
    EXPECT_FALSE(low["retryable"].asBool());
    const auto required=low["required_fee_una"].asUInt64();
    const auto vsize=low["virtual_size"].asUInt64();
    // Three actions, no transparent inputs: priced at 1 una/vB, about 12.4k.
    EXPECT_EQ(required,vsize);EXPECT_GT(required,12000u);EXPECT_LT(required,13000u);
    nothing_left("after the default fee");
    const auto [short_request,short_by_one]=spend(0xa8,required-1);(void)short_request;
    EXPECT_EQ(short_by_one["error_code"].asString(),"fee_below_minimum") << short_by_one.toStyledString();
    EXPECT_EQ(short_by_one["required_fee_una"].asUInt64(),required);
    nothing_left("after one una short");

    // The exact fee the refusal named is admitted, at exactly the size it gave.
    const auto [request,queued]=spend(0xa9,required);
    ASSERT_FALSE(queued.isMember("error")) << queued.toStyledString();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        orchard::Hash op{};op[0]=0xa9;
        ASSERT_EQ(ServiceProofTerminal(use->OrchardProofs(),op),wallet::OrchardProofJobs::State::Succeeded);
    }
    din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=request["request_id"];
    const auto finished=rpc_context_wallet_orchard_finishspend(ctx,finish);
    ASSERT_FALSE(finished.isMember("error")) << finished.toStyledString();
    ASSERT_TRUE(finished["admitted"].asBool()) << finished.toStyledString();
    const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(finished["txid"].asString()));
    ASSERT_TRUE(bool(pooled));
    EXPECT_EQ(pooled->tx.GetVirtualSize(),vsize) << "queue-time size differs from the admitted transaction";
    EXPECT_EQ(pooled->tx.ExplicitFee(),std::optional<uint64_t>(required));
    ASSERT_TRUE(f.Mine(pooled->tx));
    deliver();
    // The payment went to the account's own address: only the fee left it.
    EXPECT_EQ(f.Account().account.Scan().BalanceUna(),450000u-required);
    f.context.tx_ingress=nullptr;
}

// v8.2.8 fee estimate: every client sent a fixed fee and learned the right one
// only from a refusal. wallet.orchard.estimatefee names it first. It runs the
// queue path's own note selection and sizing, repeated until the fee covers
// the size that fee itself produces, and changes nothing. What it names is
// exactly what the queue then accepts, and one una less is refused with the
// same figure.
TEST(WalletV3NativeOrchardSpend, EstimateFeeNamesTheFeeTheQueueAcceptsAndReservesNothing) {
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f,"v3-native-orchard-fee-estimate-index");
    std::string error;
    const auto deliver=[&]{
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
    };
    deliver();
    f.context.tx_ingress=f.f.ingress.get();
    auto ctx=f.RequestContext();
    const auto created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    (void)f.Mine(ShieldThreeNotes(f,f.AccountKeys(),150000));
    deliver();
    ASSERT_EQ(f.Account().account.Scan().BalanceUna(),450000u);
    ASSERT_EQ(f.f.ingress->mempool().getMinFeeRate(),1.0);
    const auto revision=f.Account().revision;

    const auto intent=[&](uint64_t amount){
        din::Json request,pay;
        request["account"]=Json::UInt64(3);
        request["payments"]=din::arr();request["outputs"]=din::arr();
        pay["address"]=created["address"];pay["amount_una"]=Json::UInt64(amount);
        request["payments"].append(pay);
        return request;
    };
    const auto estimate=[&](uint64_t amount){return rpc_context_wallet_orchard_estimatefee(ctx,intent(amount));};
    uint8_t tag=0xc0;
    const auto queue=[&](uint64_t amount,uint64_t fee){
        auto request=intent(amount);
        request["expected_revision"]=Json::UInt64(f.Account().revision);
        std::vector<uint8_t> id(32);id[0]=++tag;request["request_id"]=util::hex(id);
        request["fee_una"]=Json::UInt64(fee);
        return std::pair{request,rpc_context_wallet_orchard_queuespend(ctx,request)};
    };
    const auto untouched=[&](const char* when){
        EXPECT_EQ(f.Account().revision,revision) << when;
        const auto balance=rpc_context_wallet_orchard_getbalance(ctx,OrchardOperationListRequest());
        EXPECT_EQ(balance["reserved_confirmed_una"].asUInt64(),0u) << when << balance.toStyledString();
        EXPECT_EQ(balance["unreserved_confirmed_una"].asUInt64(),450000u) << when;
        const auto listed=rpc_context_wallet_orchard_listoperations(ctx,OrchardOperationListRequest());
        ASSERT_TRUE(listed["operations"].isArray()) << when << listed.toStyledString();
        EXPECT_TRUE(listed["operations"].empty()) << when;
    };

    // One note covers it: two actions (the payment and the change).
    const auto small=estimate(100000);
    ASSERT_FALSE(small.isMember("error")) << small.toStyledString();
    EXPECT_EQ(small["actions"].asUInt(),2u);
    EXPECT_EQ(small["required_fee_una"].asUInt64(),small["virtual_size"].asUInt64());
    EXPECT_GT(small["required_fee_una"].asUInt64(),9000u);EXPECT_LT(small["required_fee_una"].asUInt64(),10000u);
    EXPECT_EQ(small["account_revision"].asUInt64(),revision);
    // Two notes cover the amount, but not the amount plus the fee two actions
    // need: the fee itself pulls in the third note, and that is three actions.
    const auto pulled=estimate(295000);
    ASSERT_FALSE(pulled.isMember("error")) << pulled.toStyledString();
    EXPECT_EQ(pulled["actions"].asUInt(),3u);
    EXPECT_GT(pulled["required_fee_una"].asUInt64(),12000u);EXPECT_LT(pulled["required_fee_una"].asUInt64(),13000u);
    // All three notes, with room for the fee.
    const auto large=estimate(400000);
    ASSERT_FALSE(large.isMember("error")) << large.toStyledString();
    EXPECT_EQ(large["actions"].asUInt(),3u);
    // More than the account can pay once the fee is counted: said, not guessed.
    const auto beyond=estimate(449000);
    ASSERT_TRUE(beyond.isMember("error")) << beyond.toStyledString();
    EXPECT_EQ(beyond["error_code"].asString(),"insufficient_funds") << beyond.toStyledString();
    EXPECT_FALSE(beyond.isMember("required_fee_una"));
    // The queue says the same.
    const auto unpaid=queue(449000,20000).second;
    ASSERT_TRUE(unpaid.isMember("error")) << unpaid.toStyledString();
    EXPECT_EQ(unpaid["error_code"].asString(),"insufficient_funds") << unpaid.toStyledString();
    // An unknown account and a malformed intent are refused.
    {auto other=intent(100000);other["account"]=Json::UInt64(9);
     EXPECT_TRUE(rpc_context_wallet_orchard_estimatefee(ctx,other).isMember("error"));
     auto extra=intent(100000);extra["fee_una"]=Json::UInt64(1);
     EXPECT_TRUE(rpc_context_wallet_orchard_estimatefee(ctx,extra).isMember("error"));}
    untouched("after the estimates");

    // The queue agrees with every estimate: one una less is refused, naming
    // the estimate, and nothing is left behind.
    for(const auto& [amount,answer]:{std::pair{uint64_t(100000),small},std::pair{uint64_t(295000),pulled},std::pair{uint64_t(400000),large}}){
        const auto fee=answer["required_fee_una"].asUInt64();
        const auto [low_request,low]=queue(amount,fee-1);(void)low_request;
        ASSERT_TRUE(low.isMember("error")) << amount << low.toStyledString();
        EXPECT_EQ(low["error_code"].asString(),"fee_below_minimum") << amount << low.toStyledString();
        EXPECT_EQ(low["required_fee_una"].asUInt64(),fee) << amount;
        EXPECT_EQ(low["virtual_size"].asUInt64(),answer["virtual_size"].asUInt64()) << amount;
    }
    untouched("after the refused queue attempts");

    // The estimated fee is accepted and admitted at exactly the estimated size.
    const auto fee=pulled["required_fee_una"].asUInt64();
    const auto [request,queued]=queue(295000,fee);
    ASSERT_FALSE(queued.isMember("error")) << queued.toStyledString();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        orchard::Hash op{};op[0]=tag;
        ASSERT_EQ(ServiceProofTerminal(use->OrchardProofs(),op),wallet::OrchardProofJobs::State::Succeeded);
    }
    din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=request["request_id"];
    const auto finished=rpc_context_wallet_orchard_finishspend(ctx,finish);
    ASSERT_FALSE(finished.isMember("error")) << finished.toStyledString();
    ASSERT_TRUE(finished["admitted"].asBool()) << finished.toStyledString();
    const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(finished["txid"].asString()));
    ASSERT_TRUE(bool(pooled));
    EXPECT_EQ(pooled->tx.GetVirtualSize(),pulled["virtual_size"].asUInt64());
    EXPECT_EQ(pooled->tx.ExplicitFee(),std::optional<uint64_t>(fee));
    // With those notes held, an estimate counts only what is left.
    const auto after=estimate(100000);
    EXPECT_EQ(after["error_code"].asString(),"insufficient_funds") << after.toStyledString();
    f.context.tx_ingress=nullptr;
}

// v8.2.7 cancel: a queued (Reserved, unsigned) operation held its notes and
// blocked the desktop's Orchard page with no way out. cancelreserved removes
// it and releases the notes, frees its finished proof, and refuses an unknown
// or signed operation without changing anything.
TEST(WalletV3NativeOrchardSpend, CancelReservedReleasesQueuedSpendAndRefusesSigned) {
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f,"v3-native-orchard-cancel-index");
    std::string error;
    const auto deliver=[&]{
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
    };
    deliver();
    f.context.tx_ingress=f.f.ingress.get();
    auto ctx=f.RequestContext();
    const auto created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    (void)f.Mine(ShieldThreeNotes(f,f.AccountKeys(),150000));
    deliver();
    ASSERT_EQ(f.Account().account.Scan().BalanceUna(),450000u);

    constexpr uint64_t fee=20000;
    const auto id_hex=[](uint8_t tag){std::vector<uint8_t> id(32);id[0]=tag;return util::hex(id);};
    const auto spend=[&](uint8_t tag){
        din::Json request,pay;
        request["account"]=Json::UInt64(3);
        request["expected_revision"]=Json::UInt64(f.Account().revision);
        request["request_id"]=id_hex(tag);
        request["fee_una"]=Json::UInt64(fee);
        request["payments"]=din::arr();request["outputs"]=din::arr();
        pay["address"]=created["address"];pay["amount_una"]=Json::UInt64(400000);
        request["payments"].append(pay);
        return rpc_context_wallet_orchard_queuespend(ctx,request);
    };
    const auto cancel=[&](const std::string& id){
        din::Json request;request["account"]=Json::UInt64(3);request["operation_id"]=id;
        return rpc_context_wallet_orchard_cancelreserved(ctx,request);
    };
    const auto reserved=[&]{
        return rpc_context_wallet_orchard_getbalance(ctx,OrchardOperationListRequest())["reserved_confirmed_una"].asUInt64();
    };
    const auto listed=[&]{
        return rpc_context_wallet_orchard_listoperations(ctx,OrchardOperationListRequest())["operations"];
    };
    const auto job=[&](uint8_t tag){
        auto use=WalletService::AcquireWalletUse(f.wallet);
        orchard::Hash op{};op[0]=tag;return use->OrchardProofs().Query(op);
    };

    // A queued spend holds all three notes, and its proof finishes.
    const auto queued=spend(0xc1);
    ASSERT_FALSE(queued.isMember("error")) << queued.toStyledString();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        orchard::Hash op{};op[0]=0xc1;
        ASSERT_EQ(ServiceProofTerminal(use->OrchardProofs(),op),wallet::OrchardProofJobs::State::Succeeded);
    }
    ASSERT_EQ(reserved(),450000u);
    ASSERT_EQ(listed().size(),1u);
    ASSERT_EQ(listed()[0]["durable_state"].asString(),"reserved");

    // An unknown ID is refused and changes nothing.
    const auto revision_before=f.Account().revision;
    const auto unknown=cancel(id_hex(0xc9));
    EXPECT_EQ(unknown["error_code"].asString(),"operation_not_found") << unknown.toStyledString();
    EXPECT_EQ(f.Account().revision,revision_before);
    EXPECT_EQ(reserved(),450000u);

    // Cancelling the queued spend releases its notes and frees its proof slot.
    const auto cancelled=cancel(listed()[0]["operation_id"].asString());
    ASSERT_FALSE(cancelled.isMember("error")) << cancelled.toStyledString();
    EXPECT_TRUE(cancelled["cancelled"].asBool());
    EXPECT_EQ(cancelled["account"].asUInt64(),3u);
    EXPECT_EQ(cancelled["operation_id"].asString(),id_hex(0xc1));
    EXPECT_EQ(cancelled["account_revision"].asUInt64(),f.Account().revision);
    EXPECT_EQ(f.Account().revision,revision_before+1);
    EXPECT_TRUE(listed().empty()) << listed().toStyledString();
    EXPECT_EQ(reserved(),0u);
    EXPECT_FALSE(job(0xc1).has_value()) << "the finished proof of a cancelled operation still holds a slot";
    din::Json stale;stale["account"]=Json::UInt64(3);stale["request_id"]=id_hex(0xc1);
    const auto refinished=rpc_context_wallet_orchard_finishspend(ctx,stale);
    EXPECT_TRUE(refinished.isMember("error")) << "a cancelled operation was finished: " << refinished.toStyledString();
    EXPECT_TRUE(listed().empty());

    // The released notes pay a new request, which is signed and admitted.
    const auto again=spend(0xc2);
    ASSERT_FALSE(again.isMember("error")) << again.toStyledString();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        orchard::Hash op{};op[0]=0xc2;
        ASSERT_EQ(ServiceProofTerminal(use->OrchardProofs(),op),wallet::OrchardProofJobs::State::Succeeded);
    }
    din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=id_hex(0xc2);
    const auto finished=rpc_context_wallet_orchard_finishspend(ctx,finish);
    ASSERT_FALSE(finished.isMember("error")) << finished.toStyledString();
    ASSERT_TRUE(finished["admitted"].asBool()) << finished.toStyledString();

    // A signed operation cannot be cancelled here, and stays as it was.
    const auto signed_revision=f.Account().revision;
    const auto refused=cancel(id_hex(0xc2));
    EXPECT_EQ(refused["error_code"].asString(),"operation_signed") << refused.toStyledString();
    EXPECT_FALSE(refused["retryable"].asBool());
    EXPECT_EQ(f.Account().revision,signed_revision);
    ASSERT_EQ(listed().size(),1u);
    EXPECT_EQ(listed()[0]["durable_state"].asString(),"signed");
    EXPECT_EQ(reserved(),450000u);

    const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(finished["txid"].asString()));
    ASSERT_TRUE(bool(pooled));
    ASSERT_TRUE(f.Mine(pooled->tx));
    deliver();
    EXPECT_EQ(f.Account().account.Scan().BalanceUna(),450000u-fee);
    f.context.tx_ingress=nullptr;
}

// Issue #1030. A miner submits a valid block on the tip while the node
// prefers another block at that height (lower hash, equal work) that it has
// not connected. The block is kept, not refused: the node must say so, and
// must not tell the miner "block-rejected", which reads as invalid work.
// When the submitted block is the preferred one, it is connected.
TEST(WalletV3NativeOrchardSpend, AMinedBlockThatLosesToAKeptSiblingIsReportedAsKeptNotRejected) {
    for(const bool submitted_wins:{false,true}) {
        OrchardCreationFixture f;
        NativeV3IndexScope v3(f,submitted_wins?"v3-mined-sibling-wins-index":"v3-mined-sibling-kept-index");
        din::Json request;request["address"]=OrchardMiningPayout;
        {   // The sibling: of the first valid hashes, take the middle one, so
            // that later blocks can fall on either side of it.
            const auto first=::rpc_mining_getjob(f.execution,request);
            ASSERT_TRUE(first.isMember("job_id"))<<first.toStyledString();
            auto h=OrchardRpcMiningFixture::Header(first);const auto bound=uint256::FromHexUnsafe(first["target"].asString());
            std::vector<std::pair<uint256,uint32_t>> valid;
            for(uint32_t nonce=0;nonce<400000&&valid.size()<65;++nonce){h.nonce=nonce;const auto x=h.GetHash();if(!(bound<x))valid.emplace_back(x,nonce);}
            ASSERT_EQ(valid.size(),65u);std::sort(valid.begin(),valid.end());
            din::Json solution;solution["job_id"]=first["job_id"];solution["nonce"]=valid[32].second;
            ASSERT_TRUE(::rpc_mining_submit(f.execution,solution).isNull());
            ASSERT_EQ(f.f.service->GetActiveTip()->hash,valid[32].first);
        }
        const auto sibling=f.f.service->GetActiveTip()->hash;const auto height=uint32_t(f.f.service->GetActiveTip()->height);
        // The sibling stays known to the node, but is no longer the tip.
        ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,f.f.service->GetActiveTip()));

        const auto parent=f.f.service->GetActiveTip()->hash;
        ASSERT_EQ(uint32_t(f.f.service->GetActiveTip()->height)+1,height);
        const auto job=::rpc_mining_getjob(f.execution,request);
        ASSERT_TRUE(job.isMember("job_id"))<<job.toStyledString();
        if(!submitted_wins&&job["height"].asUInt()!=height) {
            // Asking for a job let the node reconnect the removed sibling by
            // itself (seen on the Linux CI runner; not on macOS). The job is
            // then for the next height and the situation under test, a known
            // sibling that is not connected, cannot be produced this way here.
            // Where it was seen to arise every time (macOS), that not arising
            // is a failure to look at, not something to pass over.
#ifdef __APPLE__
            FAIL()<<"the node reconnected the removed sibling before a job was issued; job height "
                <<job["height"].asUInt()<<", sibling height "<<height;
#else
            GTEST_SKIP()<<"the node reconnected the removed sibling before a job was issued; job height "
                <<job["height"].asUInt()<<", sibling height "<<height;
#endif
        }
        auto header=OrchardRpcMiningFixture::Header(job);
        // Equal work: the lower hash is preferred. Choose which side the new block falls on.
        const auto target=uint256::FromHexUnsafe(job["target"].asString());
        din::Json answer;bool tried=false;uint256 hash;size_t enough_work=0;
        for(uint32_t nonce=0;nonce<400000&&!tried;++nonce) {
            header.nonce=nonce;hash=header.GetHash();
            if(target<hash)continue;                               // not enough work
            ++enough_work;
            if((hash<sibling)!=submitted_wins)continue;            // on the other side of the tie
            // A job issued in the same second as the sibling's is the same
            // header, so one of its nonces is the sibling itself: sending it
            // again reconnects the sibling, which is not the case under test.
            if(hash==sibling)continue;
            din::Json solution;solution["job_id"]=job["job_id"];solution["nonce"]=nonce;
            answer=::rpc_mining_submit(f.execution,solution);tried=true;
        }
        ASSERT_TRUE(tried)<<"no nonce on the wanted side of the tie; with enough work: "<<enough_work
            <<" sibling "<<sibling.GetHex()<<" target "<<target.GetHex();
        if(submitted_wins) {
            EXPECT_TRUE(answer.isNull())<<answer.toStyledString();
            EXPECT_EQ(f.f.service->GetActiveTip()->hash,hash);
            continue;
        }
        ASSERT_TRUE(answer.isObject())<<"a block that lost to its sibling was reported as connected";
        EXPECT_EQ(answer["code"].asString(),"block-retained")<<answer.toStyledString();
        EXPECT_NE(answer["code"].asString(),"block-rejected");
        EXPECT_NE(answer["error"].asString().find("kept"),std::string::npos)<<answer.toStyledString();
        {   // The same solution sent again gets the same answer; nothing changes.
            din::Json again;again["job_id"]=job["job_id"];again["nonce"]=header.nonce;
            EXPECT_EQ(::rpc_mining_submit(f.execution,again),answer);
        }
        // Kept means kept: its body is stored, and the tip did not move to it.
        const auto stored=f.f.service->getRuntimeBlockByHash(hash);
        EXPECT_TRUE(stored.ok());
        EXPECT_NE(f.f.service->GetActiveTip()->hash,hash);
        EXPECT_TRUE(f.f.service->GetActiveTip()->hash==parent||f.f.service->GetActiveTip()->hash==sibling);
        // The node carries on by itself: the sibling it preferred is the one
        // it is waiting to connect, and its next retry connects it.
        EXPECT_EQ(ShieldedStateStartupTestAccess::ParentRetryCandidate(*f.f.service),std::optional<uint256>(sibling));
        ShieldedStateStartupTestAccess::PumpParentRetryAt(*f.f.service,
            ShieldedStateStartupTestAccess::ParentRetryAfter(*f.f.service)+std::chrono::seconds(31));
        EXPECT_EQ(f.f.service->GetActiveTip()->hash,sibling);
    }
}

// An unsigned operation saved by the first Orchard builds holds a plan this
// build cannot rebuild. Asked to finish after a restart (its proof is gone),
// it is cancelled cleanly: nothing is sent, its money is free, and the answer
// says to make the payment again. Nothing is reported as damaged.
TEST(WalletV3NativeOrchardSpend, AnUnsignedOperationWithAnOldPlanIsCancelledWhenAskedToFinish) {
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f,"v3-native-orchard-old-plan-index");
    std::string error;
    const auto deliver=[&]{
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
    };
    deliver();
    f.context.tx_ingress=f.f.ingress.get();
    auto ctx=f.RequestContext();
    const auto created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    (void)f.Mine(ShieldThreeNotes(f,f.AccountKeys(),150000));
    deliver();
    const auto id_hex=[](uint8_t tag){std::vector<uint8_t> id(32);id[0]=tag;return util::hex(id);};
    const auto listing=[&]{return rpc_context_wallet_orchard_listoperations(ctx,OrchardOperationListRequest());};
    const auto reserved=[&]{
        return rpc_context_wallet_orchard_getbalance(ctx,OrchardOperationListRequest())["reserved_confirmed_una"].asUInt64();
    };
    din::Json request,pay;
    request["account"]=Json::UInt64(3);request["expected_revision"]=Json::UInt64(f.Account().revision);
    request["request_id"]=id_hex(0xd7);request["fee_una"]=Json::UInt64(20000);
    request["payments"]=din::arr();request["outputs"]=din::arr();
    pay["address"]=created["address"];pay["amount_una"]=Json::UInt64(400000);request["payments"].append(pay);
    ASSERT_FALSE(rpc_context_wallet_orchard_queuespend(ctx,request).isMember("error"));
    {   // As after a restart: the proof that was being made is gone.
        auto use=WalletService::AcquireWalletUse(f.wallet);orchard::Hash op{};op[0]=0xd7;
        ASSERT_EQ(ServiceProofTerminal(use->OrchardProofs(),op),wallet::OrchardProofJobs::State::Succeeded);
        (void)use->OrchardProofs().TakeResult(op);
        ASSERT_FALSE(use->OrchardProofs().Query(op).has_value());
    }
    ASSERT_EQ(reserved(),450000u);
    struct OldPlans {
        OldPlans(){wallet::OrchardOperationQueue::ReportCurrentPlansAsVersion1ForTest(true);}
        ~OldPlans(){wallet::OrchardOperationQueue::ReportCurrentPlansAsVersion1ForTest(false);}
    };
    din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=id_hex(0xd7);
    {
        OldPlans old;
        const auto before=listing();
        ASSERT_EQ(before["operations"].size(),1u);
        EXPECT_EQ(before["operations"][0]["saved_plan_version"].asUInt(),1u);
        EXPECT_EQ(before["unsigned_version_1_plans"].asUInt64(),1u);
        const auto retired=rpc_context_wallet_orchard_finishspend(ctx,finish);
        EXPECT_EQ(retired["error_code"].asString(),"saved_plan_retired") << retired.toStyledString();
        EXPECT_TRUE(retired["cancelled"].asBool());EXPECT_FALSE(retired["retryable"].asBool());
        EXPECT_NE(retired["error"].asString().find("Make the payment again"),std::string::npos) << retired.toStyledString();
        const auto after=listing();
        ASSERT_FALSE(after.isMember("error")) << after.toStyledString();
        EXPECT_TRUE(after["operations"].empty()) << after.toStyledString();
        EXPECT_EQ(after["unsigned_version_1_plans"].asUInt64(),0u);
    }
    EXPECT_EQ(reserved(),0u);EXPECT_EQ(f.f.ingress->mempool().size(),0u);
    EXPECT_EQ(f.Account().account.Scan().BalanceUna(),450000u);
    // The payment is made again and goes through.
    request["expected_revision"]=Json::UInt64(f.Account().revision);request["request_id"]=id_hex(0xd8);
    ASSERT_FALSE(rpc_context_wallet_orchard_queuespend(ctx,request).isMember("error"));
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);orchard::Hash op{};op[0]=0xd8;
        ASSERT_EQ(ServiceProofTerminal(use->OrchardProofs(),op),wallet::OrchardProofJobs::State::Succeeded);
    }
    finish["request_id"]=id_hex(0xd8);
    const auto sent=rpc_context_wallet_orchard_finishspend(ctx,finish);
    ASSERT_TRUE(sent["admitted"].asBool()) << sent.toStyledString();
    f.context.tx_ingress=nullptr;
}

// A signed payment that this node is known never to have handed to the
// network can be cancelled, and only such a one. The fixture below signs a
// payment as the finish request does, without submitting it.
namespace {
struct SignedSpendCancel {
    OrchardCreationFixture f;
    std::optional<NativeV3IndexScope> v3; // None: the older kind of wallet index.
    ExecutionContext ctx;
    din::Json created;
    std::string error;
    explicit SignedSpendCancel(const char* name){
        if(name)v3.emplace(f,name);
        Deliver();f.context.tx_ingress=f.f.ingress.get();ctx=f.RequestContext();
        created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
        OrchardAdmissionFixture::Require(!created.isMember("error"));
        (void)f.Mine(ShieldThreeNotes(f,f.AccountKeys(),150000));Deliver();
        OrchardAdmissionFixture::Require(f.Account().account.Scan().BalanceUna()==450000u);
    }
    ~SignedSpendCancel(){f.context.tx_ingress=nullptr;}
    void Deliver(){
        if(f.wallet->RecoverActiveWalletFromCanonicalSource(&error)!=WalletService::CanonicalRecovery::AppliedPrefix)
            throw std::runtime_error("delivery at height "+std::to_string(f.f.service->GetActiveTip()->height)+": "+error);
    }
    static std::string Id(uint8_t tag){std::vector<uint8_t> id(32);id[0]=tag;return util::hex(id);}
    static orchard::Hash Op(uint8_t tag){orchard::Hash op{};op[0]=tag;return op;}
    // Queued as an older node would have: the fee is below today's floor.
    din::Json Queue(uint8_t tag,uint64_t fee,bool floor=true,uint64_t amount=400000){
        din::Json request,pay;
        request["account"]=Json::UInt64(3);request["expected_revision"]=Json::UInt64(f.Account().revision);
        request["request_id"]=Id(tag);request["fee_una"]=Json::UInt64(fee);
        request["payments"]=din::arr();request["outputs"]=din::arr();
        pay["address"]=created["address"];pay["amount_una"]=Json::UInt64(amount);request["payments"].append(pay);
        auto& pool=f.f.ingress->mempool();const auto before=pool.getMinFeeRate();if(!floor)pool.setMinFeeRate(0.0);
        auto result=rpc_context_wallet_orchard_queuespend(ctx,request);pool.setMinFeeRate(before);
        if(!result.isMember("error")){
            auto use=WalletService::AcquireWalletUse(f.wallet);
            OrchardAdmissionFixture::Require(ServiceProofTerminal(use->OrchardProofs(),Op(tag))==wallet::OrchardProofJobs::State::Succeeded);
        }
        return result;
    }
    // Sign and store, as wallet.orchard.finishspend does, and submit nothing.
    std::vector<uint8_t> SignOnly(uint8_t tag){
        auto use=WalletService::AcquireWalletUse(f.wallet);auto source=ChainstateService::AcquireWalletIndexUse(f.f.service);
        const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        const auto view=f.f.service->getRuntimeAccountReplayForWallet(use->Wallet(),session);OrchardAdmissionFixture::Require(view.ok());
        const auto context=(*view)->Profile();
        const wallet::OrchardAccountDelivery::Profile profile{context.domain,context.activation_height,3};
        auto& jobs=use->OrchardProofs();
        const auto captured=wallet::OrchardAccountDelivery::ReadStoredCatalogRequestProofForReplay(
            use->Wallet(),session,profile,**view,Op(tag),false,jobs,true);
        OrchardAdmissionFixture::Require(captured.proof&&captured.durable.spend_request);
        const auto envelope=orchard::TransactionEnvelope::Create(0,{},captured.durable.spend_request->outputs,
            captured.durable.spend_request->fee_una,captured.proof->Bytes());
        const auto authorization=f.f.service->AuthorizeOrchardWalletTransaction(envelope,profile.domain,profile.activation);
        OrchardAdmissionFixture::Require(bool(authorization));
        (void)wallet::OrchardAccountDelivery::FinalizeCatalogProofForReplay(use->Wallet(),session,profile,**view,Op(tag),*authorization,jobs);
        return authorization->Orchard().CanonicalBytes();
    }
    din::Json Finish(uint8_t tag){
        din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=Id(tag);
        return rpc_context_wallet_orchard_finishspend(ctx,finish);
    }
    din::Json Cancel(uint8_t tag,std::optional<din::Json> accept=din::Json(true)){
        din::Json request;request["account"]=Json::UInt64(3);request["operation_id"]=Id(tag);
        if(accept)request["may_still_confirm"]=*accept;
        return rpc_context_wallet_orchard_cancelsigned(ctx,request);
    }
    // What another device with the same words has signed: nothing is left of it here.
    std::vector<uint8_t> SignElsewhere(uint8_t tag,uint64_t amount){
        OrchardAdmissionFixture::Require(!Queue(tag,20000,true,amount).isMember("error"));
        auto signed_there=SignOnly(tag);OrchardAdmissionFixture::Require(!Cancel(tag).isMember("error"));return signed_there;
    }
    // Writes the account as `change` makes it, as a request would, without proofs.
    template<class F> void Store(uint32_t number,F change){
        const auto current=f.Account(number);auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();auto seed=lease->CopyRecoverySeed(lease->Session());
        const auto next=change(current.account,orchard::WalletKeys::FromSeed(seed->Bytes(),number));
        f.Sql("BEGIN IMMEDIATE");
        const auto inventory=wallet::OrchardOwnershipInventory::Read(lease->Database(),seed->Bytes());
        const auto found=std::find_if(inventory.accounts.begin(),inventory.accounts.end(),[&](const auto& a){return a.entry.account==number;});
        OrchardAdmissionFixture::Require(found!=inventory.accounts.end());
        orchard::WalletSnapshotStore store(lease->Database(),found->identity,seed->Bytes());
        (void)store.StageReplaceRetaining(current.revision,next.Encode());f.Sql("COMMIT");
    }
    din::Json Listed(){return rpc_context_wallet_orchard_listoperations(ctx,OrchardOperationListRequest())["operations"];}
    uint64_t Reserved(){return rpc_context_wallet_orchard_getbalance(ctx,OrchardOperationListRequest())["reserved_confirmed_una"].asUInt64();}
    bool MayHaveLeft(uint8_t tag){
        auto use=WalletService::AcquireWalletUse(f.wallet);const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        return wallet::OrchardAccountDelivery::SubmissionMayHaveLeft(use->Wallet(),session,Op(tag));
    }
};
}
TEST(WalletV3NativeOrchardSpend, ASignedPaymentThatNeverLeftCanBeCancelledAndOnlySuchAOne) {
    SignedSpendCancel t("v3-native-orchard-cancel-signed-index");auto& f=t.f;
    // Signed with a fee that today's mempool refuses; handed to nothing.
    ASSERT_FALSE(t.Queue(0xa1,5000,false).isMember("error"));
    // Not signed yet: this request refuses and points to the other one.
    {const auto early=t.Cancel(0xa1);EXPECT_EQ(early["error_code"].asString(),"operation_not_signed")<<early.toStyledString();}
    (void)t.SignOnly(0xa1);
    ASSERT_EQ(t.Listed().size(),1u);
    EXPECT_EQ(t.Listed()[0]["durable_state"].asString(),"signed");
    ASSERT_TRUE(t.Listed()[0].isMember("may_have_left"));EXPECT_FALSE(t.Listed()[0]["may_have_left"].asBool());
    EXPECT_FALSE(t.MayHaveLeft(0xa1));EXPECT_EQ(t.Reserved(),450000u);
    // The mempool refuses it. It still never left.
    const auto refused=t.Finish(0xa1);ASSERT_FALSE(refused.isMember("error"))<<refused.toStyledString();
    EXPECT_FALSE(refused["admitted"].asBool());EXPECT_EQ(f.f.ingress->mempool().size(),0u);
    EXPECT_FALSE(t.Listed()[0]["may_have_left"].asBool());
    // The caller must accept what the node cannot know.
    const auto revision=f.Account().revision;
    for(const auto& unsaid:std::vector<std::optional<din::Json>>{std::nullopt,din::Json(false),din::Json("true")}){
        const auto ask=t.Cancel(0xa1,unsaid);
        EXPECT_EQ(ask["error_code"].asString(),"confirmation_required")<<ask.toStyledString();
    }
    {const auto unknown=t.Cancel(0xa9);EXPECT_EQ(unknown["error_code"].asString(),"operation_not_found")<<unknown.toStyledString();}
    EXPECT_EQ(f.Account().revision,revision);EXPECT_EQ(t.Reserved(),450000u);
    // Cancelled: the entry is gone and its notes are free.
    const auto cancelled=t.Cancel(0xa1);ASSERT_FALSE(cancelled.isMember("error"))<<cancelled.toStyledString();
    EXPECT_TRUE(cancelled["cancelled"].asBool());EXPECT_EQ(cancelled["operation_id"].asString(),SignedSpendCancel::Id(0xa1));
    EXPECT_EQ(cancelled["account_revision"].asUInt64(),f.Account().revision);EXPECT_EQ(f.Account().revision,revision+1);
    EXPECT_TRUE(t.Listed().empty())<<t.Listed().toStyledString();EXPECT_EQ(t.Reserved(),0u);
    // It is never sent afterwards: not by a finish, and not by a finish that
    // had already read it (the attempt itself is refused).
    EXPECT_TRUE(t.Finish(0xa1).isMember("error"));EXPECT_EQ(f.f.ingress->mempool().size(),0u);
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);const auto session=use->Wallet().AcquireDatabaseLease()->Session();
        EXPECT_THROW(wallet::OrchardAccountDelivery::RecordSubmissionAttempt(use->Wallet(),session,SignedSpendCancel::Op(0xa1)),
            wallet::OrchardOperationNotCancellable);
    }
    EXPECT_EQ(t.Cancel(0xa1)["error_code"].asString(),"operation_not_found");
    // The freed notes pay a new request, which is admitted. That one cannot be
    // cancelled: while it waits in the mempool, and after it has left it.
    ASSERT_FALSE(t.Queue(0xa2,20000).isMember("error"));
    const auto sent=t.Finish(0xa2);ASSERT_TRUE(sent["admitted"].asBool())<<sent.toStyledString();
    EXPECT_TRUE(t.Listed()[0]["may_have_left"].asBool());
    const auto after=f.Account().revision;
    EXPECT_EQ(t.Cancel(0xa2)["error_code"].asString(),"operation_in_mempool");
    ASSERT_TRUE(f.f.ingress->mempool().removeTransaction(uint256::FromHexUnsafe(sent["txid"].asString())));
    EXPECT_EQ(t.Cancel(0xa2)["error_code"].asString(),"operation_may_have_left");
    EXPECT_EQ(f.Account().revision,after);ASSERT_EQ(t.Listed().size(),1u);EXPECT_EQ(t.Reserved(),450000u);
    // Nor once the chain has seen it.
    const auto again=t.Finish(0xa2);ASSERT_TRUE(again["admitted"].asBool())<<again.toStyledString();
    const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(again["txid"].asString()));
    ASSERT_TRUE(bool(pooled));ASSERT_TRUE(f.Mine(pooled->tx));t.Deliver();
    EXPECT_EQ(t.Cancel(0xa2)["error_code"].asString(),"operation_observed");
}
// The node cannot know whether a copy of this wallet elsewhere sent the
// payment. If it did and it confirms after the cancel here, the wallet must
// see its notes as spent, and a reorganisation must not bring the entry back.
TEST(WalletV3NativeOrchardSpend, ACancelledSignedPaymentThatConfirmsAnywayIsSeenAsSpent) {
    SignedSpendCancel t("v3-native-orchard-cancel-signed-late-index");auto& f=t.f;
    constexpr uint64_t fee=20000;
    ASSERT_FALSE(t.Queue(0xb1,fee).isMember("error"));
    const auto bytes=t.SignOnly(0xb1);
    ASSERT_FALSE(t.Cancel(0xb1).isMember("error"));
    ASSERT_TRUE(t.Listed().empty());EXPECT_EQ(t.Reserved(),0u);
    // The very transaction that was cancelled confirms (sent from elsewhere).
    ASSERT_TRUE(f.Mine(MempoolTransaction::FromOrchard(orchard::TransactionEnvelope::DecodeExact(bytes))));t.Deliver();
    EXPECT_EQ(f.Account().account.Scan().BalanceUna(),450000u-fee);
    EXPECT_TRUE(t.Listed().empty())<<t.Listed().toStyledString();
    // Its notes are spent: what is left is the payment to self and the change, not the old notes twice.
    const auto balance=rpc_context_wallet_orchard_getbalance(t.ctx,OrchardOperationListRequest());
    EXPECT_EQ(balance["confirmed_una"].asUInt64(),450000u-fee)<<balance.toStyledString();
    EXPECT_EQ(balance["reserved_confirmed_una"].asUInt64(),0u);
    const auto more=t.Queue(0xb2,fee);
    // A new payment uses what the confirmed one left (its payment to this account and its change), nothing else.
    ASSERT_FALSE(more.isMember("error"))<<more.toStyledString();
    EXPECT_EQ(t.Reserved(),450000u-fee);
}

// A node that is updated late takes back more blocks than the account keeps
// states for, its own payment among them. The account scans the chain that is
// selected now, keeps what it signed, and can pay from what it finds. However
// many blocks there are, they cost a fixed number of catalog readings.
TEST(WalletV3NativeOrchardSpend, ADeepRewindFindsTheCoinsAndPaymentsOfTheSelectedChain) {
    SignedSpendCancel t("v3-native-orchard-deep-rewind-index");auto& f=t.f;
    VerifyCatalogReuse verify_reuse;
    const auto tip=[&]{return f.f.service->GetActiveTip();};
    const auto cost=[&]{
        const auto before=wallet::OrchardAccountDelivery::CatalogCaptures();t.Deliver();
        return wallet::OrchardAccountDelivery::CatalogCaptures()-before;
    };
    const auto at_the_tip=[&]{
        const auto account=f.Account();EXPECT_EQ(account.account.Delivery().sequence,NativeOrchardHead(f));
        EXPECT_EQ(account.account.Scan().Checkpoint().block_hash,tip()->hash);
        EXPECT_LE(RetainedRows(f,3),kWindow+kSlack);return account.account.Scan().BalanceUna();
    };
    const auto pay=[&](uint8_t tag){
        const auto queued=t.Queue(tag,20000);ASSERT_FALSE(queued.isMember("error"))<<queued.toStyledString();
        const auto sent=t.Finish(tag);ASSERT_TRUE(sent["admitted"].asBool())<<sent.toStyledString();
        const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(sent["txid"].asString()));
        ASSERT_TRUE(bool(pooled));ASSERT_TRUE(f.Mine(pooled->tx));t.Deliver();
    };
    pay(0xc1);
    const auto height=tip()->height;const auto confirmed=t.Listed();ASSERT_EQ(confirmed.size(),1u);
    ASSERT_FALSE(confirmed[0]["chain_observation"].isNull())<<confirmed.toStyledString();
    for(int i=0;i<kWindow+kSlack+10;++i)(void)f.MineEmpty();
    EXPECT_LE(cost(),24u)<<"catalog readings for new blocks";
    EXPECT_EQ(at_the_tip(),430000u);
    const auto top=tip()->height;
    std::vector<std::vector<uint8_t>> undone_blocks;
    {
        const auto view=f.f.service->getRuntimeAccountReplay();ASSERT_TRUE(view.ok());
        const auto head=(*view)->Head().sequence;
        for(auto sequence=head-uint64_t(top-height);sequence<=head;++sequence)
            undone_blocks.push_back((*view)->Block(sequence)->WireBytes());
    }

    while(tip()->height>=height)ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,tip()));
    // Interrupted at its second write, the rewind leaves the account as it was.
    const auto revision=f.Account().revision;const auto rows=RetainedRows(f,3);
    f.Sql("CREATE TRIGGER refuse_deep_rewind BEFORE UPDATE ON orchard_wallet_snapshots WHEN NEW.revision="+
        std::to_string(revision+2)+" BEGIN SELECT RAISE(ABORT,'required refusal'); END");
    EXPECT_NE(f.wallet->RecoverActiveWalletFromCanonicalSource(&t.error),WalletService::CanonicalRecovery::AppliedPrefix);
    EXPECT_EQ(f.Account().revision,revision);EXPECT_EQ(RetainedRows(f,3),rows);
    f.Sql("DROP TRIGGER refuse_deep_rewind");
    EXPECT_LE(cost(),24u)<<"catalog readings for undone blocks";
    EXPECT_EQ(at_the_tip(),450000u)<<"the undone payment's notes are not back";
    // The payment is kept as signed, holds its notes again and is not confirmed.
    const auto undone=t.Listed();ASSERT_EQ(undone.size(),1u)<<undone.toStyledString();
    EXPECT_EQ(undone[0]["txid"],confirmed[0]["txid"]);EXPECT_TRUE(undone[0]["chain_observation"].isNull())<<undone.toStyledString();
    EXPECT_EQ(t.Reserved(),450000u);

    // The blocks come back, and the payment with them.
    for(const auto& bytes:undone_blocks)ASSERT_TRUE(f.Submit(bytes).accepted());
    ASSERT_EQ(tip()->height,top);
    EXPECT_LE(cost(),24u)<<"catalog readings for blocks that came back";
    EXPECT_EQ(at_the_tip(),430000u);EXPECT_EQ(t.Reserved(),0u);
    ASSERT_EQ(t.Listed().size(),1u);EXPECT_EQ(t.Listed()[0]["chain_observation"],confirmed[0]["chain_observation"]);
    // What it found again can be spent: its places in the note tree are right.
#ifdef DINERO_SHIELDED_REGTEST_FORK
    // The switch has passed: the coins move into the Dinero pool, all at once.
    RegisterOrchardAccountRpc();
    const auto call=[&](const char* name,din::Json params){
        params["account"]=Json::UInt64(3);
        return (*g_rpcRegistry.lookup(name))(t.ctx,OrchardBoundParamsForTest(t.ctx,params));
    };
    const auto offer=call("wallet.orchard.migrationinfo",din::obj());ASSERT_TRUE(offer.isMember("quote"))<<offer.toStyledString();
    EXPECT_EQ(offer["orchard_balance_una"].asUInt64(),430000u)<<offer.toStyledString();
    din::Json accept;accept["quote"]=offer["quote"];const auto moved=call("wallet.orchard.migrate",accept);
    ASSERT_TRUE(moved["admitted"].asBool())<<moved.toStyledString();
    const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(moved["txid"].asString()));
    ASSERT_TRUE(bool(pooled));ASSERT_TRUE(f.Mine(pooled->tx));t.Deliver();
    EXPECT_EQ(at_the_tip(),0u);
#else
    pay(0xc2);EXPECT_EQ(at_the_tip(),410000u);
#endif
}

// Eight payments of every kind, one in each block, that are buried deep
// enough to leave the list of waiting payments with the next block.
namespace {
struct OldPayments : SignedSpendCancel {
    std::map<std::string,din::Json> requests;
    std::vector<uint256> txids;
    std::vector<MempoolTransaction> bodies;
    int first=0;                         // The height of the first one.
    std::vector<orchard::EnvelopeInput> deposit_inputs;
    std::vector<uint8_t> rival;          // On request: signed elsewhere, of the coins of the last one.
    explicit OldPayments(const char* name,bool with_rival=false):SignedSpendCancel(name){
        using Fixture=OrchardAdmissionFixture;
        const auto own=rpc_context_wallet_getnewaddress(ctx,din::obj());
        const auto coin=own.isMember("address")?own["address"].asString():own.asString();
        const auto keep=created["address"].asString();
        first=Tip()->height+1;
        Pay(1,false,"outputs",coin,100000);Fixture::Require(Balance()==330000u);
        Pay(2,true,"payments",keep,20000);Fixture::Require(Balance()==350000u);
        for(uint8_t tag=3;tag<=8;++tag){
            if(tag==8&&with_rival)rival=SignElsewhere(9,1000);
            Pay(tag,false,"payments",keep,1000);
        }
        if(Balance()!=230000u||Waiting()!=8||Tip()->height!=first+7)
            throw std::runtime_error("payments: balance "+std::to_string(Balance())+", waiting "+std::to_string(Waiting())+
                ", height "+std::to_string(Tip()->height)+" from "+std::to_string(first));
        const auto paid=f.Account();
        for(const auto& input:paid.account.Operations().Entries().at(Op(2)).inputs)
            deposit_inputs.push_back({input.txid_wire,input.output_index});
        Fixture::Require(!deposit_inputs.empty());
        while(Tip()->height<first+7+99)(void)f.MineEmpty();
        Deliver();
    }
    CBlockIndex* Tip(){return f.f.service->GetActiveTip();}
    uint64_t Balance(){return f.Account().account.Scan().BalanceUna();}
    size_t Waiting(uint32_t account=3){return f.Account(account).account.Operations().Entries().size();}
    uint64_t Archived(){return f.Account().account.Archive().count;}
    din::Json Call(const din::Json& request,bool deposit){
        return deposit?rpc_context_wallet_orchard_queueshield(ctx,request):rpc_context_wallet_orchard_queuespend(ctx,request);
    }
    din::Json Request(uint8_t tag,const char* kind,const std::string& address,uint64_t amount){
        din::Json request,row;request["account"]=Json::UInt64(3);request["expected_revision"]=Json::UInt64(f.Account().revision);
        request["request_id"]=Id(tag);request["fee_una"]=Json::UInt64(20000);
        request["payments"]=din::arr();row["address"]=address;row["amount_una"]=Json::UInt64(amount);
        if(std::string_view(kind)=="outputs")request["outputs"]=din::arr();
        request[kind].append(row);return request;
    }
    void Pay(uint8_t tag,bool deposit,const char* kind,const std::string& address,uint64_t amount){
        auto request=Request(tag,kind,address,amount);if(!deposit&&!request.isMember("outputs"))request["outputs"]=din::arr();
        requests[Id(tag)]=request;const auto queued=Call(request,deposit);
        if(queued.isMember("error"))throw std::runtime_error(queued.toStyledString());
        {auto use=WalletService::AcquireWalletUse(f.wallet);
         OrchardAdmissionFixture::Require(ServiceProofTerminal(use->OrchardProofs(),Op(tag))==wallet::OrchardProofJobs::State::Succeeded);}
        const auto sent=deposit?rpc_context_wallet_orchard_finishshield(ctx,request):Finish(tag);
        if(!sent["admitted"].asBool())throw std::runtime_error(sent.toStyledString());
        txids.push_back(uint256::FromHexUnsafe(sent["txid"].asString()));
        const auto pooled=f.f.ingress->mempool().getMempoolEntry(txids.back());
        OrchardAdmissionFixture::Require(bool(pooled)&&bool(f.Mine(pooled->tx)));Deliver();
        bodies.push_back(pooled->tx);
    }
    // Every payment once, whatever the order.
    std::map<std::string,din::Json> Rows(){
        std::map<std::string,din::Json> rows;
        for(const auto& row:Listed())OrchardAdmissionFixture::Require(rows.emplace(row["operation_id"].asString(),row).second);
        return rows;
    }
    void Undo(int height){
        while(Tip()->height>=height)
            OrchardAdmissionFixture::Require(bool(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,Tip())));
    }
    // The node goes back to below this block and does not take it again.
    void Replace(int height){
        auto* block=Tip();while(block->height>height)block=block->pprev;
        Undo(height);std::string error;OrchardAdmissionFixture::Require(f.f.service->InvalidateBlock(block->hash,error));
    }
    // `rival` takes the note of the last payment, in the block of this height.
    int MineRival(){
        OrchardAdmissionFixture::Require(bool(f.Mine(MempoolTransaction::FromOrchard(orchard::TransactionEnvelope::DecodeExact(rival)))));
        return Tip()->height;
    }
    // Another chain from the last two payments on. One is mined again, and some
    // blocks later the other one loses its note.
    int LoseTheLastOne(){
        Replace(first+6);(void)f.MineEmpty();OrchardAdmissionFixture::Require(bool(f.Mine(bodies.at(6))));
        for(int i=0;i<4;++i)(void)f.MineEmpty();
        return MineRival();
    }
    // The node still has the blocks and connects them again.
    void ReturnTo(int height){
        while(Tip()->height<height){
            const auto before=Tip()->height;f.f.service->ActivateBestChain();
            OrchardAdmissionFixture::Require(Tip()->height>before);
        }
        Deliver();
    }
    // Saved deposits that wait for their proof, each from a public coin of its own.
    void Hold(uint32_t number,uint8_t kind,size_t count,std::vector<orchard::EnvelopeInput> coins={}){
        Store(number,[&](wallet::OrchardAccountState account,const orchard::WalletKeys& keys){
            const std::vector<orchard::WalletPayment> payments{{20000,keys.Receiver(orchard::WalletScope::External,{})}};
            for(size_t i=0;i<count;++i){
                orchard::ResolvedInput input{};input.txid_wire[0]=kind;input.txid_wire[1]=uint8_t(i);input.txid_wire[2]=1;
                if(i<coins.size()){input.txid_wire=coins[i].txid_wire;input.output_index=coins[i].output_index;}
                input.sequence=UINT32_MAX;input.amount_una=100000;input.script_pub_key=f.f.script;
                const std::vector<orchard::ResolvedInput> inputs{input};
                const std::vector<orchard::TransparentOutput> outputs{{79000,f.f.script}};
                const auto signing=orchard::SigningContext::Create(f.Domain(),0,inputs,outputs,1000);
                orchard::Hash id{};id[0]=kind;id[1]=uint8_t(i);id[2]=1;
                account=account.Reserve(id,orchard::WalletBundlePlan::PrepareShield(keys,payments).Intent(signing));
            }
            return account;
        });
    }
    void Release(uint32_t number){
        Store(number,[](wallet::OrchardAccountState account,const orchard::WalletKeys&){
            for(auto again=true;again;){
                again=false;
                for(const auto& [id,entry]:account.Operations().Entries())
                    if(entry.phase==wallet::OrchardOperationQueue::Phase::Reserved){
                        const auto held=id;account=account.CancelReserved(held);again=true;break;
                    }
            }
            return account;
        });
    }
};
}
// The list of waiting payments is small and is part of every state of the
// account. A payment that is buried deep leaves it, and nothing else changes:
// not the balance, not what the wallet shows, not what it answers. If its
// block is replaced after all, the payment is back with its coins.
TEST(WalletV3OldPrivatePayments, OldPaymentsLeaveTheListAndReturnWithTheirBlocks) {
    OldPayments t("v3-native-orchard-old-payments-index");auto& f=t.f;
    EXPECT_EQ(t.Waiting(),8u)<<"one of the eight is not deep enough yet";EXPECT_EQ(t.Archived(),0u);
    const auto shown=t.Rows();ASSERT_EQ(shown.size(),8u);
    for(const auto& [id,row]:shown)ASSERT_EQ(row["chain_observation"]["outcome"].asString(),"confirmed")<<row.toStyledString();
    // The public side of the wallet follows in smaller steps.
    const auto public_money=[&]{
        auto result=rpc_context_wallet_getbalance(t.ctx,din::obj());
        for(int i=0;i<20&&result.isMember("error");++i){t.Deliver();result=rpc_context_wallet_getbalance(t.ctx,din::obj());}
        return result;
    };
    const auto money=public_money();ASSERT_FALSE(money.isMember("error"))<<money.toStyledString();
    const auto refused=t.Cancel(3);ASSERT_TRUE(refused.isMember("error"));
    const auto again=t.Call(t.requests[t.Id(3)],false),deposit=t.Call(t.requests[t.Id(2)],true);
    ASSERT_FALSE(again.isMember("error"))<<again.toStyledString();ASSERT_FALSE(deposit.isMember("error"))<<deposit.toStyledString();

    const auto same=[&](const char* when){
        SCOPED_TRACE(when);
        EXPECT_EQ(t.Balance(),230000u);EXPECT_EQ(t.Reserved(),0u);EXPECT_EQ(t.Rows(),shown);
        const auto now=public_money();EXPECT_FALSE(now.isMember("error"))<<now.toStyledString();
        EXPECT_EQ(now["spendable"],money["spendable"]);
        EXPECT_EQ(f.Account().account.Delivery().sequence,NativeOrchardHead(f));
    };
    {
        VerifyCatalogReuse verify_reuse;
        (void)f.MineEmpty();t.Deliver();
        EXPECT_EQ(t.Waiting(),0u);EXPECT_EQ(t.Archived(),8u);same("the payments left the list");
    }
    // Asked again, the wallet knows them as before.
    EXPECT_EQ(t.Cancel(3)["error_code"],refused["error_code"])<<t.Cancel(3).toStyledString();
    const auto revision=f.Account().revision;
    for(const bool shield:{false,true}){
        const auto answer=t.Call(t.requests[t.Id(shield?2:3)],shield);const auto& before=shield?deposit:again;
        EXPECT_FALSE(answer.isMember("error"))<<answer.toStyledString();
        EXPECT_EQ(answer["operation_id"],before["operation_id"]);EXPECT_EQ(answer["durable_state"],before["durable_state"]);
    }
    EXPECT_EQ(f.Account().revision,revision);
    t.Deliver();same("a second pass");

    // The last block is replaced: nothing about these payments changes.
    const auto top=t.Tip()->height;t.Undo(top);t.Deliver();EXPECT_EQ(t.Waiting(),0u);same("one block back");
    t.ReturnTo(top);same("and forward again");

    // So are the blocks of the last four.
    t.Undo(t.first+4);t.Deliver();
    EXPECT_EQ(t.Waiting(),4u);EXPECT_EQ(t.Archived(),8u);EXPECT_EQ(t.Balance(),310000u);EXPECT_GT(t.Reserved(),0u);
    const auto undone=t.Rows();ASSERT_EQ(undone.size(),8u);
    for(uint8_t tag=1;tag<=8;++tag){
        const auto& row=undone.at(t.Id(tag));EXPECT_EQ(row["txid"],shown.at(t.Id(tag))["txid"]);
        if(tag<=4)EXPECT_EQ(row,shown.at(t.Id(tag)));
        else EXPECT_TRUE(row["chain_observation"].isNull())<<row.toStyledString();
    }
    t.ReturnTo(top);EXPECT_EQ(t.Waiting(),4u);same("their blocks are back");
}
TEST(WalletV3OldPrivatePayments, OldPaymentsLeaveTheListOfAnOlderWalletIndexToo) {
    OldPayments t(nullptr);auto& f=t.f;
    const auto shown=t.Rows();EXPECT_EQ(t.Waiting(),8u);
    const auto same=[&](const char* when){
        SCOPED_TRACE(when);EXPECT_EQ(t.Waiting(),0u);EXPECT_EQ(t.Archived(),8u);
        EXPECT_EQ(t.Balance(),230000u);EXPECT_EQ(t.Reserved(),0u);EXPECT_EQ(t.Rows(),shown);
    };
    (void)f.MineEmpty();t.Deliver();same("the payments left the list");
    const auto top=t.Tip()->height;t.Undo(top);t.Deliver();same("one block back");t.ReturnTo(top);same("and forward again");
}
// With a full list of waiting payments a new one is refused before anything is
// saved, and old ones whose blocks were replaced come back when there is room.
// A public coin that another account uses by then stays with that account.
TEST(WalletV3OldPrivatePayments, AFullListRefusesNewPaymentsAndTakesOldOnesBackLater) {
    OldPayments t("v3-native-orchard-full-list-index");auto& f=t.f;
    constexpr size_t kFull=wallet::OrchardOperationQueue::kMaxPending;
    ASSERT_FALSE(f.Call(17).isMember("error"));(void)f.MineEmpty();t.Deliver();
    ASSERT_EQ(t.Waiting(),0u);ASSERT_EQ(t.Archived(),8u);
    const auto shown=t.Rows();
    const auto own=rpc_context_wallet_orchard_getnewaddress(t.ctx,OrchardCreationRequest());ASSERT_FALSE(own.isMember("error"));
    t.Hold(3,0xe1,kFull);ASSERT_EQ(t.Waiting(),kFull);
#ifdef DINERO_SHIELDED_REGTEST_FORK
    constexpr size_t kLeft=7; // The switch has passed and released what was not signed.
#else
    constexpr size_t kLeft=kFull;
    auto spend=t.Request(0xd1,"payments",t.created["address"].asString(),1000);spend["outputs"]=din::arr();
    const auto refused=t.Call(spend,false);
    EXPECT_EQ(refused["error_code"].asString(),"too_many_pending")<<refused.toStyledString();EXPECT_TRUE(refused["retryable"].asBool());
#endif
    const auto revision=f.Account().revision;
    const auto deposit=t.Call(t.Request(0xd2,"payments",own["address"].asString(),1000),true);
    EXPECT_EQ(deposit["error_code"].asString(),"too_many_pending")<<deposit.toStyledString();EXPECT_TRUE(deposit["retryable"].asBool());
    EXPECT_EQ(f.Account().revision,revision);EXPECT_EQ(t.Waiting(),kFull);

    const auto top=t.Tip()->height;t.Undo(t.first);t.Hold(17,0xe2,1,t.deposit_inputs);t.Deliver();
    EXPECT_EQ(t.Waiting(),kLeft);EXPECT_EQ(t.Balance(),450000u);
    EXPECT_EQ(f.Account().account.Delivery().sequence,NativeOrchardHead(f));
#ifndef DINERO_SHIELDED_REGTEST_FORK
    t.Release(3);t.Deliver();
#endif
    EXPECT_EQ(t.Waiting(),7u)<<"the deposit whose coin is in use stays away, the others are back";
    EXPECT_FALSE(f.Account().account.Operations().Entries().contains(t.Op(2)));
    t.Release(17);t.Deliver();EXPECT_EQ(t.Waiting(),8u);
    t.ReturnTo(top);EXPECT_EQ(t.Rows(),shown);EXPECT_EQ(t.Balance(),230000u);EXPECT_EQ(t.Reserved(),0u);
}

namespace {
size_t WaitingOperations(OrchardCreationFixture& f){return f.Account().account.Operations().Entries().size();}
std::set<std::string> ExpiredPayments(OrchardCreationFixture& f){
    auto use=WalletService::AcquireWalletUse(f.wallet);const auto session=use->Wallet().AcquireDatabaseLease()->Session();
    std::set<std::string> txids;
    for(const auto& row:wallet::OrchardAccountDelivery::ReadExpired(use->Wallet(),session,3))txids.insert(row.txid);
    return txids;
}
std::string SignedTxid(const std::vector<uint8_t>& bytes){
    return MempoolTransaction::FromOrchard(orchard::TransactionEnvelope::DecodeExact(bytes)).GetTxid().AsUint256().GetHex();
}
}
// A payment that lost one of its notes to another device can never be mined.
// Its other notes are free once the block that took the note is 100 deep.
TEST(WalletV3OldPrivatePayments, APaymentThatLostANoteFreesItsOtherNotesOnlyWhenDeep) {
    for(const char* name:{"v3-native-orchard-lost-note-index",static_cast<const char*>(nullptr)}){
        SCOPED_TRACE(name?name:"older index");
        SignedSpendCancel t(name);auto& f=t.f;
        const auto tip=[&]{return f.f.service->GetActiveTip();};
        const auto other=t.SignElsewhere(0xd2,100000);
        ASSERT_FALSE(t.Queue(0xd1,20000).isMember("error"));const auto lost=SignedTxid(t.SignOnly(0xd1));
        ASSERT_EQ(t.Reserved(),450000u)<<"it needs all three notes";
        ASSERT_TRUE(f.Mine(MempoolTransaction::FromOrchard(orchard::TransactionEnvelope::DecodeExact(other))));t.Deliver();
        const auto height=tip()->height;
        const auto waits=[&](const char* when,uint64_t held){
            SCOPED_TRACE(when);ASSERT_EQ(t.Listed().size(),1u);const auto row=t.Listed()[0];
            EXPECT_EQ(row["txid"].asString(),lost);EXPECT_EQ(row["chain_observation"]["outcome"].asString(),"conflicted")<<row.toStyledString();
            EXPECT_EQ(WaitingOperations(f),1u);EXPECT_EQ(t.Reserved(),held);EXPECT_TRUE(ExpiredPayments(f).empty());
        };
        const auto free=[&](const char* when,uint64_t held=0){
            SCOPED_TRACE(when);EXPECT_EQ(WaitingOperations(f),0u);EXPECT_EQ(t.Reserved(),held);
            EXPECT_EQ(ExpiredPayments(f),std::set<std::string>{lost});
        };
        waits("1 deep",300000);
#ifdef DINERO_SHIELDED_REGTEST_FORK
        constexpr uint64_t kHeld=0; // The switch has passed: no note waits for an old-format payment.
#else
        constexpr uint64_t kHeld=300000;
#endif
        while(tip()->height<height+98)(void)f.MineEmpty();t.Deliver();waits("99 deep",kHeld);
        (void)f.MineEmpty();t.Deliver();free("100 deep");
        EXPECT_EQ(f.Account().account.Scan().BalanceUna(),430000u);
        // It stays gone when that block is replaced, and with the other payment itself.
        ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,tip()));t.Deliver();free("99 deep again");
        while(tip()->height>=height)ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,tip()));
        t.Deliver();free("the other payment is undone and may return",150000);
        EXPECT_EQ(f.Account().account.Scan().BalanceUna(),450000u);
    }
}
// The same for a deposit: its public coins are free again.
TEST(WalletV3OldPrivatePayments, ADepositThatLostACoinFreesItsOtherCoinsOnlyWhenDeep) {
    SignedSpendCancel t("v3-native-orchard-lost-coin-index");auto& f=t.f;
    const auto tip=[&]{return f.f.service->GetActiveTip();};
    const OutPoint taken(f.f.blocks[2].vtx.front().GetTxid(),0),kept(f.f.blocks[3].vtx.front().GetTxid(),0);
    const auto coin=f.f.replay->ProvenUtxos().at(taken);
    t.Store(3,[&](wallet::OrchardAccountState account,const orchard::WalletKeys& keys){
        std::vector<orchard::ResolvedInput> inputs;
        for(const auto& point:{taken,kept}){
            orchard::ResolvedInput input{};const auto& id=point.txid.AsUint256();
            std::copy(id.begin(),id.end(),input.txid_wire.begin());input.output_index=point.vout;
            input.sequence=UINT32_MAX;input.amount_una=100000;input.script_pub_key=f.f.script;inputs.push_back(input);
        }
        std::sort(inputs.begin(),inputs.end(),[](const auto& a,const auto& b){return a.txid_wire<b.txid_wire;});
        const std::vector<orchard::WalletPayment> payments{{20000,keys.Receiver(orchard::WalletScope::External,{})}};
        const std::vector<orchard::TransparentOutput> outputs{{179000,f.f.script}};
        const auto signing=orchard::SigningContext::Create(f.Domain(),0,inputs,outputs,1000);
        return account.Reserve(t.Op(0xd3),orchard::WalletBundlePlan::PrepareShield(keys,payments).Intent(signing));
    });
    const auto count=[&]{
        auto use=WalletService::AcquireWalletUse(f.wallet);auto lease=use->Wallet().AcquireDatabaseLease();
        const auto seed=lease->CopyRecoverySeed(lease->Session());f.Sql("BEGIN");
        const auto inputs=wallet::OrchardOwnershipInventory::Read(lease->Database(),seed->Bytes()).current_inputs.size();
        f.Sql("COMMIT");return inputs;
    };
    // The same coins that the balance and every public payment leave out.
    const auto held=[&]{
        const auto inputs=count();auto use=WalletService::AcquireWalletUse(f.wallet);
        const auto name=[](const OutPoint& at){return at.txid.AsUint256().GetHex()+":"+std::to_string(at.vout);};
        EXPECT_EQ(wallet::CoinsHeldByDeposits(use->Wallet()),
            inputs?std::set<std::string>({name(taken),name(kept)}):std::set<std::string>{});
        return inputs;
    };
    ASSERT_EQ(held(),2u);
    ASSERT_TRUE(f.Mine(MempoolTransaction(SelectionSpend(f.f,taken,coin,200000))));t.Deliver();
    const auto height=tip()->height;
    ASSERT_EQ(t.Listed().size(),1u);ASSERT_EQ(t.Listed()[0]["chain_observation"]["outcome"].asString(),"conflicted")<<t.Listed().toStyledString();
    while(tip()->height<height+98)(void)f.MineEmpty();t.Deliver();
    EXPECT_EQ(WaitingOperations(f),1u);EXPECT_EQ(held(),2u);
    (void)f.MineEmpty();t.Deliver();
    EXPECT_EQ(WaitingOperations(f),0u);EXPECT_EQ(held(),0u);
    EXPECT_EQ(ExpiredPayments(f),std::set<std::string>{""})<<"it was never signed";
}
// The chain drops a private payment. It is lost for good once another payment has
// spent its note for long enough, or once the root it was made for is gone.
TEST(WalletV3OldPrivatePayments, ADroppedPaymentIsLostWithItsNoteOrItsRootOnceThatIsDeep) {
    enum class Case{Note,Root,Returns};
    for(const auto which:{Case::Note,Case::Root,Case::Returns}){
        const bool note=which==Case::Note;
        SCOPED_TRACE(note?"another payment spent its note":which==Case::Root?"its root is gone":"its root returns");
        SignedSpendCancel t("v3-native-orchard-dropped-index");auto& f=t.f;
        const auto tip=[&]{return f.f.service->GetActiveTip();};
        const auto decoded=[](const std::vector<uint8_t>& bytes){return MempoolTransaction::FromOrchard(orchard::TransactionEnvelope::DecodeExact(bytes));};
        const OutPoint funding(f.f.blocks[1].vtx.front().GetTxid(),0); // Of the three notes.
        const MempoolTransaction taken(SelectionSpend(f.f,funding,f.f.replay->ProvenUtxos().at(funding),200000));
        const auto other=decoded(t.SignElsewhere(0xd2,100000));
        ASSERT_FALSE(t.Queue(0xd1,20000).isMember("error"));const auto dropped=decoded(t.SignOnly(0xd1));
        std::vector<CBlockIndex*> undone{tip()};ASSERT_TRUE(f.Mine(dropped));undone.insert(undone.begin(),tip());
        if(note)undone.pop_back(); // The block with the notes stays.
        {
            auto selected=f.f.service->AcquireBlockIngressActivationLock();
            const auto plan=ReadRuntimeReorgPlanUnderLock(f.f.db,f.files.get(),undone,{});ASSERT_TRUE(plan);
            (void)PersistRuntimeReorgIntentUnderLock(f.f.db,ChainWriteToken::CreateForTesting(),*plan);
        }
        for(auto* block:undone)ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,block));
        std::string error;ASSERT_TRUE(f.f.service->InvalidateBlock(undone.back()->hash,error,false))<<error;
        const auto top=undone.front()->height;
        if(which==Case::Root)ASSERT_TRUE(f.Mine(taken));
        while(tip()->height<top+1)(void)f.MineEmpty();
        if(note)ASSERT_TRUE(f.Mine(other));else (void)f.MineEmpty();
        const auto finds=[&](const std::vector<uint256>& lost,bool undecided,bool waits=false){
            const auto read=f.f.service->readmitRuntimeReorg({},2048,64*1024*1024,3);ASSERT_TRUE(read.ok());ASSERT_EQ((*read)->entries.size(),undone.size());
            const auto& entry=(*read)->entries.back();ASSERT_EQ(entry.body.GetTxid(),dropped.GetTxid());
            EXPECT_EQ(entry.present_after_attempt,waits)<<entry.result.message;
            EXPECT_EQ((*read)->lost_payments,lost)<<tip()->height;EXPECT_EQ((*read)->undecided,undecided)<<tip()->height;
        };
        const std::vector<uint256> none;std::vector<uint256> all{dropped.GetTxid().AsUint256()};
        finds(none,false); // The chain change itself is not that deep.
        (void)f.MineEmpty(); // With what waits: the deposit of the notes, where its coin is still there.
        if(which==Case::Returns){finds(none,false,true);EXPECT_TRUE(f.Mine(dropped));continue;}
        if(note){finds(none,true);(void)f.MineEmpty();finds(all,false);continue;}
        const auto read=f.f.service->readmitRuntimeReorg({},2048,64*1024*1024,3);ASSERT_TRUE(read.ok());
        all.insert(all.begin(),(*read)->entries.front().body.GetTxid().AsUint256());finds(all,false);
    }
}
// The blocks of two finished payments are replaced. One payment is mined again;
// a few blocks later another device spends the note of the other one. The wallet
// was closed until that is 100 deep: the payment does not come back. Less deep it
// does, and leaves with the next block.
TEST(WalletV3FinishedPrivatePayments, AFinishedPaymentThatLostItsNoteLaterComesBackOnlyWhileItIsRecent) {
    OldPayments t("v3-native-orchard-lost-later-index",true);auto& f=t.f;
    (void)f.MineEmpty();t.Deliver();ASSERT_EQ(t.Waiting(),0u);ASSERT_EQ(t.Archived(),8u);
    const auto lost=t.Rows().at(t.Id(8))["txid"].asString();ASSERT_NE(SignedTxid(t.rival),lost);
    const auto taken=t.LoseTheLastOne();ASSERT_EQ(taken,t.first+12);
    while(t.Tip()->height<taken+99)(void)f.MineEmpty();
    const auto waits=[&]{return f.Account().account.Operations().Entries().contains(t.Op(8));};
    const auto gone=[&](const char* when){
        SCOPED_TRACE(when);EXPECT_FALSE(waits());EXPECT_EQ(t.Reserved(),0u);EXPECT_EQ(t.Balance(),230000u);
        EXPECT_EQ(ExpiredPayments(f),std::set<std::string>{lost});
        EXPECT_EQ(t.Rows().at(t.Id(7))["chain_observation"]["outcome"].asString(),"confirmed");
    };
    t.Deliver();gone("100 deep");
    for(int i=0;i<2;++i){(void)f.MineEmpty();t.Deliver();gone("one more block");}
    t.Undo(taken+99);t.Deliver();
    EXPECT_TRUE(waits())<<"99 deep: the other payment may still be replaced";
    EXPECT_EQ(t.Rows().at(t.Id(8))["chain_observation"]["outcome"].asString(),"conflicted");
    t.ReturnTo(taken+99);gone("100 deep again");
    // The other payment leaves the chain as well, for a longer one without both.
    t.Replace(taken);while(t.Tip()->height<taken+100)(void)f.MineEmpty();
    t.Deliver();
#ifdef DINERO_SHIELDED_REGTEST_FORK
    EXPECT_FALSE(waits())<<"too late: no block after the switch can take it";
#else
    EXPECT_TRUE(waits())<<"it can be mined again";EXPECT_GT(t.Reserved(),0u);
#endif
}
#ifndef DINERO_SHIELDED_REGTEST_FORK // The switch empties the list of what waits.
// The same while the list of waiting payments is full: the two payments have no
// place in it for as long, and are told apart by what the new chain has of them.
TEST(WalletV3FinishedPrivatePayments, FinishedPaymentsWithoutAPlaceAreToldApartByTheNewChain) {
    OldPayments t("v3-native-orchard-lost-no-place-index",true);auto& f=t.f;
    (void)f.MineEmpty();t.Deliver();ASSERT_EQ(t.Archived(),8u);
    const auto lost=t.Rows().at(t.Id(8))["txid"].asString();
    const auto waits=[&](uint8_t tag){return f.Account().account.Operations().Entries().contains(t.Op(tag));};
    const auto fill=[&](uint8_t kind){t.Hold(3,kind,wallet::OrchardOperationQueue::kMaxPending-t.Waiting());};
    fill(0xe1);
    const auto taken=t.LoseTheLastOne();while(t.Tip()->height<taken+99)(void)f.MineEmpty();
    t.Deliver();EXPECT_FALSE(waits(7)||waits(8));
    EXPECT_EQ(ExpiredPayments(f),std::set<std::string>{lost})<<"the other one was mined again";
    t.Release(3);t.Deliver();EXPECT_TRUE(waits(7));EXPECT_FALSE(waits(8));
    EXPECT_EQ(t.Rows().at(t.Id(7))["chain_observation"]["outcome"].asString(),"confirmed");
}
// What was found on one chain does not count for the next one, even if the two
// differ from the very first block on.
TEST(WalletV3FinishedPrivatePayments, AFinishedPaymentWithoutAPlaceComesBackOnAChainThatHasItsNote) {
    OldPayments t("v3-native-orchard-lost-first-block-index",true);auto& f=t.f;
    (void)f.MineEmpty();t.Deliver();ASSERT_EQ(t.Archived(),8u);
    const auto lost=t.Rows().at(t.Id(8))["txid"].asString();
    const auto waits=[&]{return f.Account().account.Operations().Entries().contains(t.Op(8));};
    t.Hold(3,0xe1,wallet::OrchardOperationQueue::kMaxPending-t.Waiting());
    t.Replace(t.first+7);const auto taken=t.MineRival();ASSERT_EQ(taken,t.first+7);
    while(t.Tip()->height<taken+99)(void)f.MineEmpty();
    t.Deliver();EXPECT_FALSE(waits());EXPECT_EQ(ExpiredPayments(f),std::set<std::string>{lost});
    t.Replace(taken);while(t.Tip()->height<taken+100)(void)f.MineEmpty();
    t.Deliver();EXPECT_FALSE(waits())<<"the list is full";
    t.Release(3);t.Deliver();EXPECT_TRUE(waits())<<"it can be mined again";
}
#endif

// Undoing a block restores the account's notes from an older snapshot. The
// list of operations is not taken from that snapshot, so a cancelled entry
// must stay gone and its notes stay free.
TEST(WalletV3NativeOrchardSpend, ACancelledSignedPaymentStaysCancelledWhenABlockIsUndone) {
    SignedSpendCancel t("v3-native-orchard-cancel-signed-undo-index");auto& f=t.f;
    ASSERT_FALSE(t.Queue(0xb5,20000).isMember("error"));
    (void)t.SignOnly(0xb5);
    f.MineEmpty();t.Deliver();                       // the cancel happens after this block
    ASSERT_FALSE(t.Cancel(0xb5).isMember("error"));
    ASSERT_TRUE(t.Listed().empty());EXPECT_EQ(t.Reserved(),0u);
    f.MineEmpty();t.Deliver();
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,f.f.service->GetActiveTip()));t.Deliver();
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,f.f.service->GetActiveTip()));t.Deliver();
    EXPECT_TRUE(t.Listed().empty())<<t.Listed().toStyledString();EXPECT_EQ(t.Reserved(),0u);
    EXPECT_EQ(f.Account().account.Scan().BalanceUna(),450000u);
    EXPECT_TRUE(t.MayHaveLeft(0xb5));                // cancelled: never to be handed to anything
}

// Audit follow-up. Two DIFFERENT valid payments that spend the same notes:
// the mempool must refuse the second while the first is pending, and the
// block rule must refuse a block that holds both. Both rules were enforced
// and neither had a test with two distinct transactions.
TEST(WalletV3NativeOrchardSpend, TwoDifferentPaymentsOfTheSameNotesCannotBothBePendingOrShareABlock) {
    SignedSpendCancel t("v3-native-orchard-same-notes-index");auto& f=t.f;
    // Sign one payment, cancel it (which frees its notes), sign another with another fee.
    ASSERT_FALSE(t.Queue(0xc1,20000).isMember("error"));
    const auto first=t.SignOnly(0xc1);
    ASSERT_FALSE(t.Cancel(0xc1).isMember("error"));
    ASSERT_FALSE(t.Queue(0xc2,21000).isMember("error"));
    const auto second=t.SignOnly(0xc2);
    const auto a=orchard::TransactionEnvelope::DecodeExact(first),b=orchard::TransactionEnvelope::DecodeExact(second);
    const auto body_a=MempoolTransaction::FromOrchard(a),body_b=MempoolTransaction::FromOrchard(b);
    ASSERT_NE(body_a.GetTxid().AsUint256(),body_b.GetTxid().AsUint256());
    {   // Really the same notes: every spent-marker of one is a spent-marker of the other.
        const auto x=body_a.OrchardNullifiers(),y=body_b.OrchardNullifiers();
        ASSERT_FALSE(x.empty());
        const std::set<std::array<uint8_t,32>> xs(x.begin(),x.end()),ys(y.begin(),y.end());
        size_t shared=0;for(const auto& n:xs)shared+=ys.count(n);
        ASSERT_GE(shared,3u);
    }
    // Mempool: the first is admitted, the second is refused for the conflict, in either order.
    for(const auto& order:{std::pair{&body_a,&body_b},std::pair{&body_b,&body_a}}){
        auto& pool=f.f.ingress->mempool();pool.clear();
        const auto one=f.f.ingress->SubmitBody(*order.first,TxOrigin::INTERNAL);
        ASSERT_TRUE(one.accepted())<<one.message;
        const auto two=f.f.ingress->SubmitBody(*order.second,TxOrigin::INTERNAL);
        EXPECT_FALSE(two.accepted());
        EXPECT_NE(two.message.find("Conflicting Orchard nullifier"),std::string::npos)<<two.message;
        EXPECT_EQ(pool.size(),1u);
        EXPECT_TRUE(pool.hasTransaction(order.first->GetTxid().AsUint256()));
        EXPECT_FALSE(pool.hasTransaction(order.second->GetTxid().AsUint256()));
    }
    f.f.ingress->mempool().clear();
    // Block rule: each is valid on its own against the selected parent; together they are refused.
    auto use=WalletService::AcquireWalletUse(f.wallet);auto source=ChainstateService::AcquireWalletIndexUse(f.f.service);
    const auto session=use->Wallet().AcquireDatabaseLease()->Session();
    const auto view=f.f.service->getRuntimeAccountReplayForWallet(use->Wallet(),session);ASSERT_TRUE(view.ok());
    const auto profile=(*view)->Profile();
    const auto verified_a=f.f.service->AuthorizeOrchardWalletTransaction(a,profile.domain,profile.activation_height);
    const auto verified_b=f.f.service->AuthorizeOrchardWalletTransaction(b,profile.domain,profile.activation_height);
    ASSERT_TRUE(verified_a&&verified_b);
    const auto tip=f.f.service->GetActiveTip();ASSERT_NE(tip,nullptr);
    const consensus::OrchardTransactionContext context{uint32_t(tip->height)+1,tip->hash,profile.activation_height,profile.domain};
    const auto stored=f.f.db.getOrchardState();ASSERT_TRUE(stored.ok());
    const std::optional<storage::OrchardStoredState> parent(*stored);
    const consensus::OrchardStateLookups lookups{
        [](const uint256&)->StatusOr<bool>{return true;},     // every anchor is a past root
        [](const uint256&)->StatusOr<bool>{return false;}};   // nothing is spent yet
    const std::vector<consensus::VerifiedOrchardAuthorizations> only_a{*verified_a},only_b{*verified_b},
        both{*verified_a,*verified_b},reversed{*verified_b,*verified_a};
    EXPECT_NO_THROW((void)consensus::CheckOrchardTransactions(context,parent,only_a,lookups));
    EXPECT_NO_THROW((void)consensus::CheckOrchardTransactions(context,parent,only_b,lookups));
    for(const auto* block:{&both,&reversed}){
        bool refused=false;
        try{(void)consensus::CheckOrchardTransactions(context,parent,*block,lookups);}
        catch(const consensus::OrchardStateError& e){refused=e.Code()==consensus::OrchardStateErrorCode::DuplicateNullifier;}
        EXPECT_TRUE(refused);
    }
}

// The owner's stuck row is a queued shield. A shield's transparent inputs and
// change are held only by its entry: while it is queued no other shield can
// use the coin; once cancelled, a new shield takes the same coin and confirms.
TEST(WalletV3NativeOrchardSpend, CancelReservedShieldReleasesItsTransparentCoin) {
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f,"v3-native-cancel-shield-index");
    std::string error;
    const auto deliver=[&]{
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
    };
    deliver();
    f.context.tx_ingress=f.f.ingress.get();
    auto ctx=f.RequestContext();
    const auto created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    const auto [body,bundle]=f.Shield(f.AccountKeys());(void)bundle;
    (void)f.Mine(body);
    deliver();
    const auto own=rpc_context_wallet_getnewaddress(ctx,din::obj());
    ASSERT_FALSE(own.isMember("error")) << own.toStyledString();
    const auto own_address=own.isMember("address")?own["address"].asString():own.asString();
    const auto id_hex=[](uint8_t tag){std::vector<uint8_t> id(32);id[0]=tag;return util::hex(id);};
    const auto proved=[&](uint8_t tag){
        auto use=WalletService::AcquireWalletUse(f.wallet);
        orchard::Hash op{};op[0]=tag;return ServiceProofTerminal(use->OrchardProofs(),op);
    };
    // One transparent coin of 100000: unshield to the wallet's own address.
    {
        din::Json request,out;
        request["account"]=Json::UInt64(3);
        request["expected_revision"]=Json::UInt64(f.Account().revision);
        request["request_id"]=id_hex(0xd0);request["fee_una"]=Json::UInt64(10000);
        request["payments"]=din::arr();request["outputs"]=din::arr();
        out["address"]=own_address;out["amount_una"]=Json::UInt64(100000);request["outputs"].append(out);
        ASSERT_FALSE(rpc_context_wallet_orchard_queuespend(ctx,request).isMember("error"));
        ASSERT_EQ(proved(0xd0),wallet::OrchardProofJobs::State::Succeeded);
        din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=request["request_id"];
        const auto finished=rpc_context_wallet_orchard_finishspend(ctx,finish);
        ASSERT_TRUE(finished["admitted"].asBool()) << finished.toStyledString();
        const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(finished["txid"].asString()));
        ASSERT_TRUE(bool(pooled));ASSERT_TRUE(f.Mine(pooled->tx));
        deliver();
    }
    const auto orchard_before=f.Account().account.Scan().BalanceUna();
    const auto shield=[&](uint8_t tag){
        din::Json request,pay;
        request["account"]=Json::UInt64(3);
        request["expected_revision"]=Json::UInt64(f.Account().revision);
        request["request_id"]=id_hex(tag);request["fee_una"]=Json::UInt64(10000);
        request["payments"]=din::arr();
        pay["address"]=created["address"];pay["amount_una"]=Json::UInt64(20000);request["payments"].append(pay);
        return std::pair{request,rpc_context_wallet_orchard_queueshield(ctx,request)};
    };
    // Confirmed operations stay listed (the unshield above): look at the queued ones.
    const auto listed=[&]{
        din::Json queued=din::arr();
        const auto all=rpc_context_wallet_orchard_listoperations(ctx,OrchardOperationListRequest());
        for(const auto& op:all["operations"])
            if(op["durable_state"].asString()=="reserved")queued.append(op);
        return queued;
    };

    const auto [first_request,first]=shield(0xd1);(void)first_request;
    ASSERT_FALSE(first.isMember("error")) << first.toStyledString();
    ASSERT_EQ(listed().size(),1u);
    EXPECT_EQ(listed()[0]["durable_state"].asString(),"reserved");
    EXPECT_EQ(listed()[0]["completion_method"].asString(),"wallet.orchard.finishshield");
    // A plan saved today is the current construction, never the original one.
    ASSERT_TRUE(listed()[0].isMember("saved_plan_version")) << listed()[0].toStyledString();
    EXPECT_EQ(listed()[0]["saved_plan_version"].asUInt(),2u);
    EXPECT_EQ(rpc_context_wallet_orchard_listoperations(ctx,OrchardOperationListRequest())["unsigned_version_1_plans"].asUInt64(),0u);
    // The queued shield holds the only coin.
    const auto [blocked_request,blocked]=shield(0xd2);(void)blocked_request;
    EXPECT_TRUE(blocked.isMember("error")) << "a second shield used the held coin: " << blocked.toStyledString();
    ASSERT_EQ(listed().size(),1u);

    din::Json cancel;cancel["account"]=Json::UInt64(3);cancel["operation_id"]=id_hex(0xd1);
    const auto cancelled=rpc_context_wallet_orchard_cancelreserved(ctx,cancel);
    ASSERT_FALSE(cancelled.isMember("error")) << cancelled.toStyledString();
    EXPECT_TRUE(cancelled["cancelled"].asBool());
    EXPECT_TRUE(listed().empty()) << listed().toStyledString();

    // The released coin pays a new shield, which is admitted and confirmed.
    const auto [request,queued]=shield(0xd3);
    ASSERT_FALSE(queued.isMember("error")) << "the cancelled shield still holds its coin: " << queued.toStyledString();
    ASSERT_EQ(proved(0xd3),wallet::OrchardProofJobs::State::Succeeded);
    const auto finished=rpc_context_wallet_orchard_finishshield(ctx,request);
    ASSERT_FALSE(finished.isMember("error")) << finished.toStyledString();
    ASSERT_TRUE(finished["admitted"].asBool()) << finished.toStyledString();
    const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(finished["txid"].asString()));
    ASSERT_TRUE(bool(pooled));ASSERT_TRUE(f.Mine(pooled->tx));
    deliver();
    EXPECT_EQ(f.Account().account.Scan().BalanceUna(),orchard_before+20000u);
    f.context.tx_ingress=nullptr;
}

// v8.2.7: the fee is checked again just before an operation is signed. A
// request queued without the queue-time check (before the upgrade, or with a
// lower floor) and finished below the floor would otherwise become a signed
// operation that admission refuses on every retry and nothing can cancel.
// Refused before signing, it stays queued; cancel then releases its notes.
TEST(WalletV3NativeOrchardSpend, FinishBelowFeeFloorRefusedBeforeSigningAndStaysCancellable) {
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f,"v3-native-finish-fee-floor-index");
    std::string error;
    const auto deliver=[&]{
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
    };
    deliver();
    f.context.tx_ingress=f.f.ingress.get();
    auto ctx=f.RequestContext();
    const auto created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    (void)f.Mine(ShieldThreeNotes(f,f.AccountKeys(),150000));
    deliver();
    auto& pool=f.f.ingress->mempool();
    ASSERT_EQ(pool.getMinFeeRate(),1.0);
    std::vector<uint8_t> id(32);id[0]=0xe1;
    din::Json request,pay;
    request["account"]=Json::UInt64(3);
    request["expected_revision"]=Json::UInt64(f.Account().revision);
    request["request_id"]=util::hex(id);request["fee_una"]=Json::UInt64(10000);
    request["payments"]=din::arr();request["outputs"]=din::arr();
    pay["address"]=created["address"];pay["amount_una"]=Json::UInt64(400000);request["payments"].append(pay);
    // Queued as a pre-upgrade wallet would have: no floor at queue time.
    pool.setMinFeeRate(0.0);
    const auto queued=rpc_context_wallet_orchard_queuespend(ctx,request);
    pool.setMinFeeRate(1.0);
    ASSERT_FALSE(queued.isMember("error")) << queued.toStyledString();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        orchard::Hash op{};op[0]=0xe1;
        ASSERT_EQ(ServiceProofTerminal(use->OrchardProofs(),op),wallet::OrchardProofJobs::State::Succeeded);
    }
    const auto listed=[&]{
        return rpc_context_wallet_orchard_listoperations(ctx,OrchardOperationListRequest())["operations"];
    };
    din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=request["request_id"];
    for(int attempt=0;attempt<2;++attempt){
        SCOPED_TRACE(attempt);
        const auto refused=rpc_context_wallet_orchard_finishspend(ctx,finish);
        ASSERT_TRUE(refused.isMember("error")) << "signed below the floor: " << refused.toStyledString();
        EXPECT_EQ(refused["error_code"].asString(),"fee_below_minimum") << refused.toStyledString();
        EXPECT_GT(refused["required_fee_una"].asUInt64(),12000u);
        EXPECT_EQ(refused["required_fee_una"].asUInt64(),refused["virtual_size"].asUInt64());
        ASSERT_EQ(listed().size(),1u);
        EXPECT_EQ(listed()[0]["durable_state"].asString(),"reserved") << listed().toStyledString();
        EXPECT_FALSE(listed()[0].isMember("txid"));
    }
    EXPECT_EQ(pool.size(),0u);
    din::Json cancel;cancel["account"]=Json::UInt64(3);cancel["operation_id"]=util::hex(id);
    const auto cancelled=rpc_context_wallet_orchard_cancelreserved(ctx,cancel);
    ASSERT_FALSE(cancelled.isMember("error")) << cancelled.toStyledString();
    EXPECT_TRUE(listed().empty());
    EXPECT_EQ(rpc_context_wallet_orchard_getbalance(ctx,OrchardOperationListRequest())["reserved_confirmed_una"].asUInt64(),0u);
    f.context.tx_ingress=nullptr;
}

// The owner's case: shields have no queue-time fee check, so a queued shield
// can carry any fee. Finishing one below the floor is refused before it is
// signed, with the fee it needs; it stays queued and can be cancelled.
TEST(WalletV3NativeOrchardSpend, FinishShieldBelowFeeFloorRefusedBeforeSigningAndStaysCancellable) {
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f,"v3-native-finish-shield-fee-floor-index");
    std::string error;
    const auto deliver=[&]{
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
    };
    deliver();
    f.context.tx_ingress=f.f.ingress.get();
    auto ctx=f.RequestContext();
    const auto created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    const auto [body,bundle]=f.Shield(f.AccountKeys());(void)bundle;
    (void)f.Mine(body);
    deliver();
    const auto own=rpc_context_wallet_getnewaddress(ctx,din::obj());
    ASSERT_FALSE(own.isMember("error")) << own.toStyledString();
    const auto own_address=own.isMember("address")?own["address"].asString():own.asString();
    const auto id_hex=[](uint8_t tag){std::vector<uint8_t> id(32);id[0]=tag;return util::hex(id);};
    const auto proved=[&](uint8_t tag){
        auto use=WalletService::AcquireWalletUse(f.wallet);
        orchard::Hash op{};op[0]=tag;return ServiceProofTerminal(use->OrchardProofs(),op);
    };
    {
        din::Json request,out;
        request["account"]=Json::UInt64(3);
        request["expected_revision"]=Json::UInt64(f.Account().revision);
        request["request_id"]=id_hex(0xe0);request["fee_una"]=Json::UInt64(10000);
        request["payments"]=din::arr();request["outputs"]=din::arr();
        out["address"]=own_address;out["amount_una"]=Json::UInt64(100000);request["outputs"].append(out);
        ASSERT_FALSE(rpc_context_wallet_orchard_queuespend(ctx,request).isMember("error"));
        ASSERT_EQ(proved(0xe0),wallet::OrchardProofJobs::State::Succeeded);
        din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=request["request_id"];
        const auto finished=rpc_context_wallet_orchard_finishspend(ctx,finish);
        ASSERT_TRUE(finished["admitted"].asBool()) << finished.toStyledString();
        {   // A payment the mempool admitted is recorded as one that may have left this node.
            auto use=WalletService::AcquireWalletUse(f.wallet);orchard::Hash op{};op[0]=0xe0;
            const auto session=use->Wallet().AcquireDatabaseLease()->Session();
            EXPECT_TRUE(wallet::OrchardAccountDelivery::SubmissionMayHaveLeft(use->Wallet(),session,op));
        }
        const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(finished["txid"].asString()));
        ASSERT_TRUE(bool(pooled));ASSERT_TRUE(f.Mine(pooled->tx));
        deliver();
    }
    const auto queued_ops=[&]{
        din::Json queued=din::arr();
        const auto all=rpc_context_wallet_orchard_listoperations(ctx,OrchardOperationListRequest());
        for(const auto& op:all["operations"])if(op["durable_state"].asString()!="signed"||!op.isMember("chain_observation")||
            op["chain_observation"].isNull())queued.append(op);
        return queued;
    };
    din::Json request,pay;
    request["account"]=Json::UInt64(3);
    request["expected_revision"]=Json::UInt64(f.Account().revision);
    request["request_id"]=id_hex(0xe2);request["fee_una"]=Json::UInt64(5000); // below 1 una/vB for any shield
    request["payments"]=din::arr();
    pay["address"]=created["address"];pay["amount_una"]=Json::UInt64(20000);request["payments"].append(pay);
    // Queued as a pre-upgrade wallet would have: no floor at queue time.
    f.f.ingress->mempool().setMinFeeRate(0.0);
    const auto queued=rpc_context_wallet_orchard_queueshield(ctx,request);
    f.f.ingress->mempool().setMinFeeRate(1.0);
    ASSERT_FALSE(queued.isMember("error")) << queued.toStyledString();
    ASSERT_EQ(proved(0xe2),wallet::OrchardProofJobs::State::Succeeded);
    din::Json stored;stored["account"]=Json::UInt64(3);stored["request_id"]=id_hex(0xe2);
    for(const auto& finish:{request,stored}){
        const auto refused=rpc_context_wallet_orchard_finishshield(ctx,finish);
        ASSERT_TRUE(refused.isMember("error")) << "signed below the floor: " << refused.toStyledString();
        EXPECT_EQ(refused["error_code"].asString(),"fee_below_minimum") << refused.toStyledString();
        EXPECT_EQ(refused["required_fee_una"].asUInt64(),refused["virtual_size"].asUInt64());
        EXPECT_GT(refused["required_fee_una"].asUInt64(),5000u);
        const auto open=queued_ops();
        ASSERT_EQ(open.size(),1u) << open.toStyledString();
        EXPECT_EQ(open[0]["durable_state"].asString(),"reserved") << open.toStyledString();
    }
    EXPECT_EQ(f.f.ingress->mempool().size(),0u);
    din::Json cancel;cancel["account"]=Json::UInt64(3);cancel["operation_id"]=id_hex(0xe2);
    const auto cancelled=rpc_context_wallet_orchard_cancelreserved(ctx,cancel);
    ASSERT_FALSE(cancelled.isMember("error")) << cancelled.toStyledString();
    EXPECT_TRUE(queued_ops().empty()) << queued_ops().toStyledString();
    f.context.tx_ingress=nullptr;
}

// A shield's size depends on the coins chosen for it, so its fee could only
// be judged once it was signed: it was queued and proved, and only then
// refused. The size the chosen coins give is known when they are chosen. A
// fee below the floor now refuses before anything is reserved, and names a
// fee that is then accepted all the way into the mempool.
TEST(WalletV3NativeOrchardSpend, ShieldBelowFeeFloorRefusedBeforeReservingAndNamesTheFeeThatWorks) {
    OrchardCreationFixture f;
    NativeV3IndexScope v3(f,"v3-native-queue-shield-fee-floor-index");
    std::string error;
    const auto deliver=[&]{
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
    };
    deliver();
    f.context.tx_ingress=f.f.ingress.get();
    auto ctx=f.RequestContext();
    const auto created=rpc_context_wallet_orchard_createaccount(ctx,OrchardCreationRequest());
    ASSERT_FALSE(created.isMember("error")) << created.toStyledString();
    const auto [body,bundle]=f.Shield(f.AccountKeys());(void)bundle;
    (void)f.Mine(body);
    deliver();
    const auto own=rpc_context_wallet_getnewaddress(ctx,din::obj());
    ASSERT_FALSE(own.isMember("error")) << own.toStyledString();
    const auto own_address=own.isMember("address")?own["address"].asString():own.asString();
    const auto id_hex=[](uint8_t tag){std::vector<uint8_t> id(32);id[0]=tag;return util::hex(id);};
    const auto proved=[&](uint8_t tag){
        auto use=WalletService::AcquireWalletUse(f.wallet);
        orchard::Hash op{};op[0]=tag;return ServiceProofTerminal(use->OrchardProofs(),op);
    };
    {   // Give the wallet a transparent coin of its own to shield.
        din::Json request,out;
        request["account"]=Json::UInt64(3);
        request["expected_revision"]=Json::UInt64(f.Account().revision);
        request["request_id"]=id_hex(0xf0);request["fee_una"]=Json::UInt64(10000);
        request["payments"]=din::arr();request["outputs"]=din::arr();
        out["address"]=own_address;out["amount_una"]=Json::UInt64(100000);request["outputs"].append(out);
        ASSERT_FALSE(rpc_context_wallet_orchard_queuespend(ctx,request).isMember("error"));
        ASSERT_EQ(proved(0xf0),wallet::OrchardProofJobs::State::Succeeded);
        din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=request["request_id"];
        const auto finished=rpc_context_wallet_orchard_finishspend(ctx,finish);
        ASSERT_TRUE(finished["admitted"].asBool()) << finished.toStyledString();
        const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(finished["txid"].asString()));
        ASSERT_TRUE(bool(pooled));ASSERT_TRUE(f.Mine(pooled->tx));
        deliver();
    }
    ASSERT_EQ(f.f.ingress->mempool().getMinFeeRate(),1.0);
    const auto open_ops=[&]{
        din::Json open=din::arr();
        const auto all=rpc_context_wallet_orchard_listoperations(ctx,OrchardOperationListRequest());
        for(const auto& op:all["operations"])if(!op.isMember("chain_observation")||op["chain_observation"].isNull())open.append(op);
        return open;
    };
    const auto shield=[&](uint8_t tag,uint64_t fee){
        din::Json request,pay;
        request["account"]=Json::UInt64(3);
        request["expected_revision"]=Json::UInt64(f.Account().revision);
        request["request_id"]=id_hex(tag);request["fee_una"]=Json::UInt64(fee);
        request["payments"]=din::arr();
        pay["address"]=created["address"];pay["amount_una"]=Json::UInt64(20000);request["payments"].append(pay);
        return rpc_context_wallet_orchard_queueshield(ctx,request);
    };
    const auto revision=f.Account().revision;const auto bytes=f.Snapshot();
    const auto low=shield(0xf1,5000);
    ASSERT_TRUE(low.isMember("error")) << "queued below the floor: " << low.toStyledString();
    EXPECT_EQ(low["error_code"].asString(),"fee_below_minimum") << low.toStyledString();
    EXPECT_FALSE(low["retryable"].asBool());
    const auto required=low["required_fee_una"].asUInt64();
    EXPECT_EQ(required,low["virtual_size"].asUInt64());   // the floor is 1 una per virtual byte
    EXPECT_GT(required,5000u);
    // Nothing was reserved, written or queued for proving.
    EXPECT_TRUE(open_ops().empty()) << open_ops().toStyledString();
    EXPECT_EQ(f.Account().revision,revision);EXPECT_EQ(f.Snapshot(),bytes);
    // One una short is still refused; the named fee is accepted.
    const auto short_by_one=shield(0xf2,required-1);
    EXPECT_EQ(short_by_one["error_code"].asString(),"fee_below_minimum") << short_by_one.toStyledString();
    EXPECT_TRUE(open_ops().empty());EXPECT_EQ(f.Snapshot(),bytes);
    const auto queued=shield(0xf3,required);
    ASSERT_FALSE(queued.isMember("error")) << queued.toStyledString();
    ASSERT_EQ(proved(0xf3),wallet::OrchardProofJobs::State::Succeeded);
    din::Json finish;finish["account"]=Json::UInt64(3);finish["request_id"]=id_hex(0xf3);
    const auto finished=rpc_context_wallet_orchard_finishshield(ctx,finish);
    ASSERT_FALSE(finished.isMember("error")) << finished.toStyledString();
    ASSERT_TRUE(finished["admitted"].asBool()) << finished.toStyledString();
    const auto pooled=f.f.ingress->mempool().getMempoolEntry(uint256::FromHexUnsafe(finished["txid"].asString()));
    ASSERT_TRUE(bool(pooled));
    // The size priced at queue time is the signed size: exactly for taproot
    // coins, and never below it (a key-hash signature varies by a byte or two).
    const auto actual=uint64_t(pooled->tx.GetVirtualSize());
    EXPECT_LE(actual,required);EXPECT_LE(required-actual,queued["input_count"].asUInt64());
    bool taproot=true;
    for(const auto& input:pooled->tx.Orchard().Inputs())taproot=taproot&&input.witness.size()==1;
    if(taproot)EXPECT_EQ(actual,required);
    f.context.tx_ingress=nullptr;
}

// The size of a shield from the coins chosen for it.
TEST(WalletV3NativeOrchardSpend, ShieldSizeBoundKnowsOnlyTheCoinsTheSignerSigns) {
    const auto coin=[](uint8_t tag,std::vector<uint8_t> script){
        orchard::ResolvedInput input;input.txid_wire[0]=tag;input.sequence=UINT32_MAX;input.amount_una=50000;
        input.script_pub_key=std::move(script);return input;
    };
    std::vector<uint8_t> taproot(34,7);taproot[0]=0x51;taproot[1]=0x20;
    std::vector<uint8_t> keyhash(22,7);keyhash[0]=0;keyhash[1]=20;
    std::vector<uint8_t> other{0x76,0xa9,0x14};other.resize(25,7);
    const std::vector<orchard::TransparentOutput> change{{1000,taproot}};
    const std::vector<orchard::ResolvedInput> one{coin(1,taproot)},two{coin(1,taproot),coin(2,taproot)},
        mixed{coin(1,taproot),coin(2,keyhash)},unknown{coin(1,taproot),coin(2,other)};
    const auto a=wallet::ShieldVirtualSizeBound(one,change,1,10000);
    const auto b=wallet::ShieldVirtualSizeBound(two,change,1,10000);
    const auto c=wallet::ShieldVirtualSizeBound(mixed,change,1,10000);
    ASSERT_TRUE(a&&b&&c);
    // Each input adds its 48 unsigned bytes in full and its witness at a quarter.
    EXPECT_EQ(*b-*a,48u+(4u+64u)/4u);
    EXPECT_GT(*c,*b);EXPECT_LE(*c-*b,(4u+73u+4u+33u-4u-64u+3u)/4u);
    EXPECT_EQ(wallet::ShieldVirtualSizeBound(one,{},1,10000),*a-(12u+34u));
    EXPECT_EQ(wallet::ShieldVirtualSizeBound(one,change,2,10000),a);     // two actions either way
    EXPECT_GT(*wallet::ShieldVirtualSizeBound(one,change,3,10000),*a);
    EXPECT_FALSE(wallet::ShieldVirtualSizeBound(unknown,change,1,10000));
    // More coins than one transaction can take are refused, before anything is reserved.
    std::vector<orchard::ResolvedInput> many;
    for(uint32_t n=0;n<900;++n){many.push_back(coin(1,taproot));many.back().output_index=n;}
    const auto refusal=[&](size_t count)->std::string{
        try{const auto size=wallet::ShieldVirtualSizeBound(std::span(many).first(count),change,1,10000);return size?"":"unknown";}
        catch(const std::exception& e){return e.what();}
    };
    EXPECT_EQ(refusal(750),"");EXPECT_EQ(refusal(900).rfind("Too many coins for one deposit. Nothing was sent.",0),0u)<<refusal(900);
    // A key-hash coin has a longer signature: fewer of them fit.
    for(auto& input:many)input.script_pub_key=keyhash;
    EXPECT_EQ(refusal(550),"");EXPECT_EQ(refusal(600).rfind("Too many coins for one deposit. Nothing was sent.",0),0u)<<refusal(600);
}

} // namespace dinero
