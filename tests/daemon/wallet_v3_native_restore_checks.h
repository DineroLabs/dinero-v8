#pragma once
// v8.2.4 (#939 follow-up): restoring a wallet from its seed on a full-archive
// v3 node. Included with the native v3 Orchard spend checks (Orchard-origin
// only): uses CanonicalRecoveryFixture, NativeV3IndexScope and NativeTestCount.

#include "wallet/bip39.h"
#include "wallet/pq_derivation.h"
#include "consensus/pq/scheme_registry.h"
#include "wallet/taproot_keys.h"
#include "external/bech32/bech32.hpp"
#include "consensus/coin_type.h"
#include "crypto/hd_keychain.h"
#include "daemon/runtime_replay_cancellation.h"

namespace dinero {

namespace {
constexpr const char* kV3RestoreMnemonic =
    "abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon about";
}

din::Json RestoreOnV3(CanonicalRecoveryFixture& f,const char* name,const char* mnemonic,
                     const char* password="restore-pass"){
    ExecutionContext ctx;ctx.daemon=&f.context;
    din::Json params(Json::arrayValue);
    params.append(name);params.append(mnemonic);params.append("");params.append(password);
    return rpc_context_wallet_restore(ctx,params);
}
void ExpectRestoredOnV3(CanonicalRecoveryFixture& f,const din::Json& restored,const char* name){
    ASSERT_FALSE(restored.isMember("error")) << restored.toStyledString();
    EXPECT_TRUE(restored["success"].asBool()) << restored.toStyledString();
    EXPECT_FALSE(restored.isMember("warning")) << restored.toStyledString();
    EXPECT_EQ(restored["history_recovery"].asString(),"native_v3_after_unlock") << restored.toStyledString();
    auto use=WalletService::AcquireWalletUse(f.wallet);
    ASSERT_EQ(use->Wallet().getCurrentWalletName(),name);
    auto lease=use->Wallet().AcquireDatabaseLease();
    EXPECT_FALSE(lease->SealedFreshBirthHeight(lease->Session()).has_value())
        << "a restored seed must never skip the historical replay";
}

// The seed owns a pre-v3 transparent coin (H101). On a v3 node wallet.restore
// creates the wallet without a legacy rescan; after unlock the native route
// enrolls it with a FULL replay (no fresh birth: a restored seed has history),
// so the historical coin is found and the balance is certified.
TEST(WalletV3NativeRestore, RestoredSeedRecoversTransparentHistoryOnV3) {
    CanonicalRecoveryFixture f(true,true);   // "canonical-recovery" owns the H101 coin
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-restore-index");
    const auto restored=RestoreOnV3(f,"restored-on-v3",kV3RestoreMnemonic);
    ExpectRestoredOnV3(f,restored,"restored-on-v3");
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet("restore-pass",0);
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->NativeV3TransparentState(),
            WalletManager::NativeV3State::Complete);
    }
    ExecutionContext ctx;ctx.daemon=&f.context;ctx.walletName="restored-on-v3";
    const auto balance=rpc_context_wallet_getbalance(ctx,din::obj());
    ASSERT_FALSE(balance.isMember("error")) << balance.toStyledString();
    // H101 historical coin (spendable) and the H102 coinbase (immature): both
    // predate the restore and are found only by the full replay.
    EXPECT_NEAR(balance["breakdown"]["spendable"].asDouble(),0.01,1e-9) << balance.toStyledString();
    EXPECT_NEAR(balance["breakdown"]["unspendable"].asDouble(),100.0,1e-9) << balance.toStyledString();
}

namespace {
// The Taproot address at m/86'/coin'/0'/chain/index of the restored words.
std::string RestoreSeedAddress(int chain,int index) {
    std::vector<uint8_t> seed;
    OrchardAdmissionFixture::Require(bip39::MnemonicToSeed(kV3RestoreMnemonic,"",seed));
    const auto key=crypto::HDKeychain::fromSeed(seed).derive(86|0x80000000)
        .derive(consensus::DINERO_COIN_TYPE|0x80000000).derive(0x80000000).derive(uint32_t(chain)).derive(uint32_t(index));
    const auto pubkey=key.getPublicKey();
    OrchardAdmissionFixture::Require(pubkey.size()==33);
    std::array<uint8_t,32> internal{},output{};
    std::copy(pubkey.begin()+1,pubkey.end(),internal.begin());
    OrchardAdmissionFixture::Require(TaprootKeys::ComputeTweakedPubkey(internal,output));
    return bech32::Encode("rdin",1,std::vector<uint8_t>(output.begin(),output.end()),bech32::Encoding::BECH32M);
}
std::string RestoreState(CanonicalRecoveryFixture& f,const char* name) {
    ExecutionContext ctx;ctx.daemon=&f.context;ctx.walletName=name;
    return rpc_context_wallet_getwalletinfo(ctx,din::obj())["restore_recovery"]["state"].asString();
}
// Worker passes until the restore is reported complete; returns how many.
int FinishRestore(CanonicalRecoveryFixture& f,const char* name) {
    std::string error;
    for(int pass=1;pass<=12;++pass) {
        OrchardAdmissionFixture::Require(f.wallet->RecoverActiveWalletFromCanonicalSource(&error)==
            WalletService::CanonicalRecovery::AppliedPrefix);
        if(RestoreState(f,name)=="complete")return pass;
    }
    throw std::runtime_error("The restore never completed: "+error);
}
double RestoredTotal(CanonicalRecoveryFixture& f,const char* name) {
    ExecutionContext ctx;ctx.daemon=&f.context;ctx.walletName=name;
    const auto balance=rpc_context_wallet_getbalance(ctx,din::obj());
    if(balance.isMember("error"))throw std::runtime_error(balance.toStyledString());
    return balance["breakdown"]["spendable"].asDouble()+balance["breakdown"]["unspendable"].asDouble();
}
} // namespace

// The words do not say how many addresses the wallet had used. Coins far past
// the first ones are found, receive and change: the restore looks further until
// 100 addresses in a row are unused, and is not called complete before that.
TEST(WalletV3NativeRestore, CoinsFarPastTheFirstAddressesAreFound) {
    CanonicalRecoveryFixture f(true,true);
    ASSERT_EQ(RestoreSeedAddress(0,0),f.receive_address);
    uint64_t mined=0;
    const std::vector<std::pair<int,int>> paid{{0,90},{0,180},{0,270},{0,360},{0,450},{1,95},{1,190},{1,270}};
    for(const auto& [chain,index]:paid) {
        f.receive_address=RestoreSeedAddress(chain,index);
        mined+=f.MineToWallet();
    }
    NativeV3IndexScope v3(f,"v3-native-restore-far-index");
    const char* name="restored-far";
    ExpectRestoredOnV3(f,RestoreOnV3(f,name,kV3RestoreMnemonic),name);
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet("restore-pass",0);
    EXPECT_NE(RestoreState(f,name),"complete");
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_EQ(RestoreState(f,name),"in_progress") << "addresses are left to look for";
    EXPECT_LE(FinishRestore(f,name),3) << "each look covers twice the used part";
    EXPECT_NEAR(RestoredTotal(f,name),0.01+double(mined)/1e8,1e-8);
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_FALSE(use->Wallet().AcquireDatabaseLease()->NativeV3PoolNeedsExtension());
    }
    // A new address is one that was never paid, nor handed out before it.
    ExecutionContext request;request.daemon=&f.context;request.walletName=name;
    const auto next=NativeIssue(request);
    ASSERT_TRUE(next.isMember("address")) << next.toStyledString();
    EXPECT_EQ(next["address"].asString(),RestoreSeedAddress(0,451));
    f.wallet->Stop();
}

// A wallet with an ordinary history is found with one look at the chain, and
// its next addresses do not cost a new one each.
TEST(WalletV3NativeRestore, OrdinaryHistoryNeedsOneLook) {
    CanonicalRecoveryFixture f(true,true);
    uint64_t mined=0;
    for(const int index:{25,70,100}) {
        f.receive_address=RestoreSeedAddress(0,index);
        mined+=f.MineToWallet();
    }
    NativeV3IndexScope v3(f,"v3-native-restore-one-look-index");
    const char* name="restored-one-look";
    ExpectRestoredOnV3(f,RestoreOnV3(f,name,kV3RestoreMnemonic),name);
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet("restore-pass",0);
    EXPECT_EQ(FinishRestore(f,name),1);
    EXPECT_NEAR(RestoredTotal(f,name),0.01+double(mined)/1e8,1e-8);
    ExecutionContext request;request.daemon=&f.context;request.walletName=name;
    for(int index=101;index<=115;++index) {
        const auto next=NativeIssue(request);
        ASSERT_TRUE(next.isMember("address")) << next.toStyledString();
        EXPECT_EQ(next["address"].asString(),RestoreSeedAddress(0,index));
    }
    EXPECT_EQ(RestoreState(f,name),"complete");
    f.wallet->Stop();
}

// The same for P2MR addresses, 20 unused ones in a row.
TEST(WalletV3NativeRestore, P2MRCoinsPastTheFirstAddressesAreFound) {
    CanonicalRecoveryFixture f(true,true);
    f.MineEmpty();
    NativeV3IndexScope v3(f,"v3-native-restore-p2mr-index");
    const auto address=[&](int index) {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();sqlite3_stmt* q=nullptr;
        OrchardAdmissionFixture::Require(sqlite3_prepare_v2(lease->Database(),
            "SELECT address FROM native_v3_p2mr_pool WHERE idx=?",-1,&q,nullptr)==SQLITE_OK);
        sqlite3_bind_int(q,1,index);
        OrchardAdmissionFixture::Require(sqlite3_step(q)==SQLITE_ROW);
        std::string text(reinterpret_cast<const char*>(sqlite3_column_text(q,0)));
        sqlite3_finalize(q);return text;
    };
    // The words give the same addresses each time: the first restore shows them.
    ExpectRestoredOnV3(f,RestoreOnV3(f,"p2mr-first",kV3RestoreMnemonic),"p2mr-first");
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet("restore-pass",0);
    (void)FinishRestore(f,"p2mr-first");
    uint64_t mined=0;
    for(const int index:{18,32}){f.receive_address=address(index);mined+=f.MineToWallet();}
    const char* name="p2mr-second";
    ExpectRestoredOnV3(f,RestoreOnV3(f,name,kV3RestoreMnemonic),name);
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet("restore-pass",0);
    EXPECT_EQ(FinishRestore(f,name),2) << "20 unused ones past the last coin were looked for too";
    EXPECT_NEAR(RestoredTotal(f,name),0.01+double(mined)/1e8,1e-8);
    // An address that only the second look added is watched, and is passed over
    // when it is paid.
    f.receive_address=address(54);mined+=f.MineToWallet();
    EXPECT_EQ(FinishRestore(f,name),1);
    EXPECT_NEAR(RestoredTotal(f,name),0.01+double(mined)/1e8,1e-8);
    ExecutionContext request;request.daemon=&f.context;request.walletName=name;
    const auto next=NativeIssue(request,"p2mr");
    ASSERT_TRUE(next.isMember("address")) << next.toStyledString();
    EXPECT_EQ(next["address"].asString(),address(55));
    f.wallet->Stop();
}

// The same words are used on two computers. Addresses that the other one was
// paid on are passed over here, and the pool grows although this wallet handed
// out none of them.
TEST(WalletV3NativeRestore, AddressesPaidByAnotherCopyArePassedOver) {
    CanonicalRecoveryFixture f(true,true);
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-restore-copy-index");
    std::string error;
    const auto deliver=[&]{return f.wallet->RecoverActiveWalletFromCanonicalSource(&error)==
        WalletService::CanonicalRecovery::AppliedPrefix;};
    ASSERT_TRUE(deliver()) << error;
    const int rows=NativeReceiveRows(WalletService::AcquireWalletUse(f.wallet)->Wallet());
    std::string p2mr;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();sqlite3_stmt* q=nullptr;
        OrchardAdmissionFixture::Require(sqlite3_prepare_v2(lease->Database(),
            "SELECT address FROM native_v3_p2mr_pool ORDER BY idx DESC LIMIT 1",-1,&q,nullptr)==SQLITE_OK);
        OrchardAdmissionFixture::Require(sqlite3_step(q)==SQLITE_ROW);
        p2mr=reinterpret_cast<const char*>(sqlite3_column_text(q,0));sqlite3_finalize(q);
    }
    f.receive_address=RestoreSeedAddress(0,rows-1);(void)f.MineToWallet();
    f.receive_address=p2mr;(void)f.MineToWallet();
    ExecutionContext request;request.daemon=&f.context;request.walletName="canonical-recovery";
    din::Json taproot,quantum;
    for(int pass=0;pass<4;++pass) {
        ASSERT_TRUE(deliver()) << error;
        taproot=NativeIssue(request);quantum=NativeIssue(request,"p2mr");
        if(taproot.isMember("address")&&quantum.isMember("address"))break;
    }
    ASSERT_TRUE(taproot.isMember("address")) << taproot.toStyledString();
    EXPECT_EQ(taproot["address"].asString(),RestoreSeedAddress(0,rows));
    ASSERT_TRUE(quantum.isMember("address")) << quantum.toStyledString();
    EXPECT_NE(quantum["address"].asString(),p2mr);
    f.wallet->Stop();
}

// Checking a wallet reads its addresses a fixed number of times, however many
// there are: ten times the addresses are ten times the rows read.
TEST(WalletV3NativeRestore, CheckingTheWalletReadsEachAddressAFixedNumberOfTimes) {
    CanonicalRecoveryFixture f(true,true);
    const auto rows_read=[&]{
        auto use=WalletService::AcquireWalletUse(f.wallet);auto lease=use->Wallet().AcquireDatabaseLease();
        auto* db=lease->Database();auto seed=lease->CopyRecoverySeed(lease->Session());
        OrchardAdmissionFixture::Require(sqlite3_exec(db,"BEGIN",nullptr,nullptr,nullptr)==SQLITE_OK);
        uint64_t rows=0;
        OrchardAdmissionFixture::Require(sqlite3_trace_v2(db,SQLITE_TRACE_PROFILE,[](unsigned,void* sum,void* statement,void*){
            *static_cast<uint64_t*>(sum)+=uint64_t(sqlite3_stmt_status(static_cast<sqlite3_stmt*>(statement),SQLITE_STMTSTATUS_FULLSCAN_STEP,1));
            return 0;},&rows)==SQLITE_OK);
        lease->ValidateRecoveryInventoryInTransaction(*seed);
        (void)sqlite3_trace_v2(db,0,nullptr,nullptr);
        OrchardAdmissionFixture::Require(sqlite3_exec(db,"ROLLBACK",nullptr,nullptr,nullptr)==SQLITE_OK);
        return rows;
    };
    const auto grow_to=[&](int count){
        auto use=WalletService::AcquireWalletUse(f.wallet);
        while(NativeReceiveRows(use->Wallet())<count)(void)use->Wallet().getNewAddress();
    };
    grow_to(20);const auto few=rows_read();
    grow_to(200);const auto many=rows_read();
    EXPECT_GT(few,0u) << "nothing was measured";
    EXPECT_LE(many,12*few) << few << " rows for 20 addresses, " << many << " for 200";
    f.wallet->Stop();
}

// An Orchard note was paid to the seed's account 0 before the node went v3.
// After restoring that seed on v3, Orchard account-0 recovery finds it from
// the authenticated v3 source.
TEST(WalletV3NativeRestore, RestoredSeedRecoversOrchardAccount0OnV3) {
    CanonicalRecoveryFixture f(true);
    std::vector<uint8_t> seed;
    ASSERT_TRUE(bip39::MnemonicToSeed(kV3RestoreMnemonic,"",seed));
    const auto keys=orchard::WalletKeys::FromSeed(seed,0);
    const auto [body,bundle]=f.Shield(keys);(void)bundle;
    (void)f.Mine(body);
    NativeV3IndexScope v3(f,"v3-native-restore-orchard-index");
    // The Qt wizard's order: restore with no password, then encrypt, then unlock.
    const auto restored=RestoreOnV3(f,"restored-orchard-on-v3",kV3RestoreMnemonic,"");
    ExpectRestoredOnV3(f,restored,"restored-orchard-on-v3");
    {
        // Right after the restore, before any worker pass: pending and reported.
        EXPECT_EQ(WalletService::AcquireWalletUse(f.wallet)->Wallet().getSetting(
            WalletManager::kOrchardAccount0RestorePendingSetting),"1");
        ExecutionContext early;early.daemon=&f.context;early.walletName="restored-orchard-on-v3";
        const auto info=rpc_context_wallet_getwalletinfo(early,din::obj());
        ASSERT_TRUE(info.isMember("orchard_account0_recovery")) << info.toStyledString();
        EXPECT_EQ(info["orchard_account0_recovery"]["state"].asString(),"in_progress");
    }
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        use->Wallet().encryptWallet("restore-pass");
        use->Wallet().unlockWallet("restore-pass",0);
    }
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(use->Wallet().AcquireDatabaseLease()->NativeV3TransparentState(),
            WalletManager::NativeV3State::Complete);
    }
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        // One full replay only: no pool extension is due after the restore
        // (the receive pool was topped up; a restored seed has no PQ master
        // on any route, so no P2MR target opens).
        EXPECT_FALSE(use->Wallet().AcquireDatabaseLease()->NativeV3PoolNeedsExtension());
    }
    ExecutionContext ctx;ctx.daemon=&f.context;ctx.walletName="restored-orchard-on-v3";
    EXPECT_EQ(restored["orchard_account0_recovery"].asString(),"automatic_after_unlock");
    // No manual RPC: the ordinary worker passes finish account-0 recovery.
    const auto pending=[&]{return WalletService::AcquireWalletUse(f.wallet)->Wallet().getSetting(
        WalletManager::kOrchardAccount0RestorePendingSetting)=="1";};
    for(int i=0;i<8&&pending();++i)
        ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
            WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_FALSE(pending()) << "account-0 recovery completes through the normal flow";
    EXPECT_FALSE(rpc_context_wallet_getwalletinfo(ctx,din::obj()).isMember("orchard_account0_recovery"));
    din::Json account;account["account"]=Json::UInt64(0);
    const auto shown=rpc_context_wallet_orchard_getbalance(ctx,account);
    ASSERT_FALSE(shown.isMember("error")) << shown.toStyledString();
    EXPECT_EQ(shown["confirmed_una"].asUInt64(),500000u) << shown.toStyledString();
    // The transparent side of the restored wallet stays certified.
    const auto balance=rpc_context_wallet_getbalance(ctx,din::obj());
    EXPECT_FALSE(balance.isMember("error")) << balance.toStyledString();
}

// The first pass makes twenty addresses, each in its own transaction. A stop
// request ends it at the next one, and the pass after the start goes on there.
TEST(WalletV3NativeRestore, AStopRequestEndsThePreparationOfAddresses) {
    CanonicalRecoveryFixture f(true);
    f.MineEmpty();
    NativeV3IndexScope v3(f,"v3-native-restore-stop-index");
    ExpectRestoredOnV3(f,RestoreOnV3(f,"restored-stopped",kV3RestoreMnemonic),"restored-stopped");
    auto use=WalletService::AcquireWalletUse(f.wallet);
    use->Wallet().unlockWallet("restore-pass",0);
    auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
    const auto session=use->Wallet().AcquireDatabaseLease()->Session();
    const auto missing=[&]{return use->Wallet().AcquireDatabaseLease()->NativeP2MRTargetMissing().size();};
    const auto pass=[&]{
        bool at_once=false;
        const auto done=f.f.service->resumeRuntimeWalletRecoveryV3IfNeeded(
            use->Wallet(),index->Index(),session,128*1024*1024,8192,&at_once);
        return done.ok()&&bool(*done);
    };
    size_t all=0;
    {
        const RuntimeReplayCancellationScope cancel([&]{all=std::max(all,missing());return all&&missing()+3<=all;});
        EXPECT_FALSE(pass());
    }
    ASSERT_GT(all,5u);
    EXPECT_EQ(missing()+3,all) << "it went on after the request";
    for(int i=0;i<8&&!pass();++i){}
    EXPECT_EQ(missing(),0u);
}

// A wallet restored while the node still reads the chain: its public coins do
// not wait for the private account, which takes a pass over its own history
// for every 32 public blocks otherwise. The worker comes back at once as long
// as there are private blocks to take.
TEST(WalletV3NativeRestore, PublicCoinsDoNotWaitForThePrivateAccount) {
    CanonicalRecoveryFixture f(true);
    std::vector<uint8_t> seed;
    ASSERT_TRUE(bip39::MnemonicToSeed(kV3RestoreMnemonic,"",seed));
    const auto [body,bundle]=f.Shield(orchard::WalletKeys::FromSeed(seed,0));(void)bundle;
    (void)f.Mine(body);
    for(int i=0;i<99;++i)f.MineEmpty();
    NativeV3IndexScope v3(f,"v3-native-restore-order-index");
    ExpectRestoredOnV3(f,RestoreOnV3(f,"restored-in-order",kV3RestoreMnemonic,""),"restored-in-order");
    auto use=WalletService::AcquireWalletUse(f.wallet);
    use->Wallet().encryptWallet("restore-pass");use->Wallet().unlockWallet("restore-pass",0);
    auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
    const auto session=use->Wallet().AcquireDatabaseLease()->Session();
    const auto saved=[&]{
        auto lease=use->Wallet().AcquireDatabaseLease();sqlite3_stmt* row=nullptr;int64_t revision=0;
        if(sqlite3_prepare_v2(lease->Database(),"SELECT revision FROM orchard_recovery_snapshots",-1,&row,nullptr)==SQLITE_OK&&
           sqlite3_step(row)==SQLITE_ROW)revision=sqlite3_column_int64(row,0);
        sqlite3_finalize(row);return revision;
    };
    bool at_once=false;
    const auto pass=[&]{
        at_once=false;
        const auto done=f.f.service->resumeRuntimeWalletRecoveryV3IfNeeded(
            use->Wallet(),index->Index(),session,128*1024*1024,8192,&at_once);
        EXPECT_TRUE(done.ok());return done.ok()&&bool(*done);
    };
    const auto pending=[&]{return use->Wallet().getSetting(WalletManager::kOrchardAccount0RestorePendingSetting)=="1";};
    EXPECT_FALSE(pass());EXPECT_TRUE(at_once) << "private blocks are left";
    ASSERT_TRUE(pending());
    const auto before=saved();ASSERT_GT(before,0);
    for(int i=0;i<40;++i)f.MineEmpty();
    EXPECT_FALSE(pass());EXPECT_TRUE(at_once);
    EXPECT_LT(use->Wallet().getBlockchainHeight(),f.f.service->GetActiveTip()->height);
    EXPECT_EQ(saved(),before) << "the private account took a turn before the public blocks";
    EXPECT_FALSE(pass());
    EXPECT_EQ(use->Wallet().getBlockchainHeight(),f.f.service->GetActiveTip()->height);
    EXPECT_GT(saved(),before);
    // A header is known whose block is still missing: the account reaches the
    // last block and waits there. The worker must wait too, not come back at once.
    const auto selected=[&](bool one_ahead){
        auto headers=std::make_shared<consensus::HeaderChainSelector>();BlockHeader last;
        for(int h=0;h<=f.f.service->GetActiveTip()->height;++h){
            last=f.f.db.getHeader(f.f.db.getBlockHashByHeight(h).value()).value();
            OrchardAdmissionFixture::Require(headers->AddHeader(last));
        }
        if(one_ahead){
            const auto parent=headers->GetHeaderValue(last.GetHash());auto next=last;
            next.prev_block_hash=last.GetHash();next.timestamp+=120;next.merkle_root.begin()[0]^=1;
            next.difficulty=GetNextWorkRequiredForCandidate(parent->height+1,next.timestamp,
                GetConsensusForNetwork(dinero::Params()),static_cast<const CBlockIndex*>(nullptr),
                &*parent,static_cast<NoChainDb*>(nullptr));
            OrchardAdmissionFixture::Require(headers->AddHeader(OrchardAdmissionFixture::SolveHeader(next)));
        }
        f.f.service->setHeaderChainSelector(headers);
    };
    selected(true);ASSERT_FALSE(f.f.service->GetSyncSnapshot().IsConverged());
    for(int i=0;i<8&&at_once;++i)(void)pass();
    EXPECT_FALSE(at_once) << "it came back at once with nothing to take";
    const auto waiting=saved();(void)pass();
    EXPECT_FALSE(at_once);EXPECT_TRUE(pending());EXPECT_EQ(saved(),waiting);
    selected(false);ASSERT_TRUE(f.f.service->GetSyncSnapshot().IsConverged());
    for(int i=0;i<8&&pending();++i)(void)pass();
    EXPECT_FALSE(pending());EXPECT_FALSE(at_once) << "nothing is left to come back for";
    EXPECT_TRUE(pass());
    ExecutionContext ctx;ctx.daemon=&f.context;ctx.walletName="restored-in-order";
    din::Json account;account["account"]=Json::UInt64(0);
    const auto shown=rpc_context_wallet_orchard_getbalance(ctx,account);
    ASSERT_FALSE(shown.isMember("error")) << shown.toStyledString();
    EXPECT_EQ(shown["confirmed_una"].asUInt64(),500000u) << shown.toStyledString();
}

// v8.2.4 (#939): the ordinary desktop restore on a v2 (full-archive) node
// also recovers Orchard account 0 with no manual RPC: wallet.restore marks
// the wallet and the runtime worker advances the recovery until complete.
TEST(OrchardAccount0Recovery, AutomaticAfterV2DesktopRestore) {
    Account0RecoveryFixture f;   // v2 index; "before-recovery" exists from the same seed
    const auto keys=f.AccountKeys(0);
    const auto [body,bundle]=f.Shield(keys);(void)bundle;
    (void)f.Mine(body);f.MineEmpty();
    ExecutionContext ctx;ctx.daemon=&f.context;
    din::Json params(Json::arrayValue);
    params.append("restored-v2");params.append(RecoveryTestPhrase);params.append("");params.append("");
    const auto restored=rpc_context_wallet_restore(ctx,params);
    ASSERT_TRUE(restored["success"].asBool()) << restored.toStyledString();
    EXPECT_EQ(restored["orchard_account0_recovery"].asString(),"automatic_after_unlock") << restored.toStyledString();
    EXPECT_FALSE(restored.isMember("history_recovery")) << "v2 keeps its legacy rescan";
    const auto pending=[&]{return WalletService::AcquireWalletUse(f.wallet)->Wallet().getSetting(
        WalletManager::kOrchardAccount0RestorePendingSetting)=="1";};
    ASSERT_TRUE(pending());
    ASSERT_FALSE(f.Catalog()->KnownInventory()) << "nothing recovered before the worker runs";
    for(int i=0;i<8&&pending();++i)(void)f.wallet->RecoverActiveWalletFromCanonicalSource();
    EXPECT_FALSE(pending()) << "account-0 recovery completes through the normal worker passes";
    const auto catalog=f.Catalog();
    ASSERT_TRUE(catalog&&catalog->recovered);
    EXPECT_EQ(f.Account(0).account.Scan().BalanceUna(),500000u);
    ctx.walletName="restored-v2";
    din::Json account;account["account"]=Json::UInt64(0);
    const auto shown=rpc_context_wallet_orchard_getbalance(ctx,account);
    ASSERT_FALSE(shown.isMember("error")) << shown.toStyledString();
    EXPECT_EQ(shown["confirmed_una"].asUInt64(),500000u) << shown.toStyledString();
}

// A recovery that cannot proceed is never silent: the worker records the
// reason and wallet.getwalletinfo reports it while the mark stays set.
TEST(WalletV3NativeRestore, RefusedAutomaticRecoveryIsReported) {
    CanonicalRecoveryFixture f(false,false);   // generated wallet: account-0 recovery refuses
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-native-restore-refused-index");
    WalletService::AcquireWalletUse(f.wallet)->Wallet().setSetting(
        WalletManager::kOrchardAccount0RestorePendingSetting,"1");
    std::string error;
    for(int i=0;i<2;++i)(void)f.wallet->RecoverActiveWalletFromCanonicalSource(&error);
    ExecutionContext ctx;ctx.daemon=&f.context;ctx.walletName="canonical-recovery";
    const auto info=rpc_context_wallet_getwalletinfo(ctx,din::obj());
    ASSERT_TRUE(info.isMember("orchard_account0_recovery")) << info.toStyledString();
    EXPECT_EQ(info["orchard_account0_recovery"]["state"].asString(),"in_progress");
    EXPECT_FALSE(info["orchard_account0_recovery"]["detail"].asString().empty()) << info.toStyledString();
}

// The automatic recovery is bound to the restored wallet's session: after
// a switch to another wallet, a pass for the old session writes nothing,
// and the new wallet's markers are never touched by the old recovery.
TEST(OrchardAccount0Recovery, AutomaticRecoveryStaysWithItsWallet) {
    Account0RecoveryFixture f;
    ExecutionContext ctx;ctx.daemon=&f.context;
    din::Json params(Json::arrayValue);
    params.append("restored-a");params.append(RecoveryTestPhrase);params.append("");params.append("");
    ASSERT_TRUE(rpc_context_wallet_restore(ctx,params)["success"].asBool());
    uint64_t session_a=0;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        session_a=use->Wallet().AcquireDatabaseLease()->Session();
        ASSERT_EQ(use->Wallet().getSetting(WalletManager::kOrchardAccount0RestorePendingSetting),"1");
        use->Wallet().open("before-recovery");   // switch to wallet B
        EXPECT_EQ(use->Wallet().getSetting(WalletManager::kOrchardAccount0RestorePendingSetting),"");
        use->Wallet().setSetting(WalletManager::kOrchardAccount0RestoreStatusSetting,"b-untouched");
    }
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        auto index=ChainstateService::AcquireWalletIndexUse(f.f.service);
        f.f.service->continueRestoredOrchardAccount0(use->Wallet(),session_a);   // stale session
        f.f.service->continueRestoredOrchardAccount0(use->Wallet(),0);           // B: nothing pending
        EXPECT_EQ(use->Wallet().getSetting(WalletManager::kOrchardAccount0RestoreStatusSetting),"b-untouched");
        EXPECT_EQ(use->Wallet().getSetting(WalletManager::kOrchardAccount0RestorePendingSetting),"");
        use->Wallet().open("restored-a");
        EXPECT_EQ(use->Wallet().getSetting(WalletManager::kOrchardAccount0RestorePendingSetting),"1")
            << "A's pending recovery survives the switch";
    }
}


namespace {
// wallet.restore with from_open_wallet: a new wallet from the open one's seed.
din::Json CopyOpenWallet(CanonicalRecoveryFixture& f,const char* name,const char* password="canonical-fixture-pass") {
    ExecutionContext ctx;ctx.daemon=&f.context;
    din::Json params;params["name"]=name;params["from_open_wallet"]=true;params["password"]=password;
    return rpc_context_wallet_restore(ctx,params);
}
void OpenWallet(CanonicalRecoveryFixture& f,const char* name,const char* password) {
    WalletService::AcquireWalletUse(f.wallet)->Wallet().open(name);
    (void)f.wallet->EnsureRuntimeWalletBindings();
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet(password,0);
}
// The open wallet becomes one from before private accounts, followed by this node.
void BecomeOldWallet(CanonicalRecoveryFixture& f) {
    std::string error;
    f.DowngradeToPreIdentityTransparentWallet();
    OrchardAdmissionFixture::Require(f.wallet->RecoverActiveWalletFromCanonicalSource(&error)==
        WalletService::CanonicalRecovery::AppliedPrefix);
    OrchardAdmissionFixture::Require(LegacyStateOf(f)==WalletManager::LegacyTransparentState::Complete);
}
// All the wallet's rows, to see that nothing in it was changed.
std::string WalletRows(CanonicalRecoveryFixture& f) {
    auto use=WalletService::AcquireWalletUse(f.wallet);auto lease=use->Wallet().AcquireDatabaseLease();
    const auto list=[&](const std::string& sql,const auto& each) {
        sqlite3_stmt* q=nullptr;
        OrchardAdmissionFixture::Require(sqlite3_prepare_v2(lease->Database(),sql.c_str(),-1,&q,nullptr)==SQLITE_OK);
        while(sqlite3_step(q)==SQLITE_ROW)each(q);
        sqlite3_finalize(q);
    };
    std::vector<std::string> tables;std::string rows;
    list("SELECT name FROM sqlite_master WHERE type='table' ORDER BY name",[&](sqlite3_stmt* q){
        tables.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(q,0)));});
    for(const auto& table:tables) {
        rows+="\n"+table;
        list("SELECT * FROM \""+table+"\"",[&](sqlite3_stmt* q){
            rows+="\n";
            for(int i=0;i<sqlite3_column_count(q);++i) {
                const auto* bytes=static_cast<const char*>(sqlite3_column_blob(q,i));
                rows+="|"+(bytes?std::string(bytes,size_t(sqlite3_column_bytes(q,i))):std::string("-"));
            }
        });
    }
    return rows;
}
void ExpectPrivateAccount(CanonicalRecoveryFixture& f,const char* name) {
    EXPECT_FALSE(WalletService::AcquireWalletUse(f.wallet)->Wallet().getSetting("orchard_account_catalog_v1").empty());
    ExecutionContext ctx;ctx.daemon=&f.context;ctx.walletName=name;
    din::Json account;account["account"]=Json::UInt64(0);
    const auto shown=rpc_context_wallet_orchard_getbalance(ctx,account);
    ASSERT_FALSE(shown.isMember("error")) << shown.toStyledString();
    EXPECT_EQ(shown["confirmed_una"].asUInt64(),0u) << shown.toStyledString();
}
} // namespace

// A wallet from before private accounts cannot be given one. A new wallet from
// the same seed shows the same public coins and has the private account. The
// old one stays as it was and keeps being followed.
TEST(WalletV3NativeRestore, OldWalletIsCopiedToOneWithAPrivateAccount) {
    CanonicalRecoveryFixture f(true,true);
    (void)f.PrepareFundedHistoricalWallet();
    uint64_t mined=f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-copy-old-index");
    BecomeOldWallet(f);
    ASSERT_EQ(LegacyBalanceReply(f)["wallet_scope"].asString(),"legacy_transparent_only");
    const double total=RestoredTotal(f,"canonical-recovery");
    ASSERT_NEAR(total,0.01+double(mined)/1e8,1e-8);
    const auto before=WalletRows(f);

    // The password is enough: the old wallet can stay locked.
    WalletService::AcquireWalletUse(f.wallet)->Wallet().lockWallet();
    const char* name="copy-of-old";
    const auto copied=CopyOpenWallet(f,name);
    ExpectRestoredOnV3(f,copied,name);
    EXPECT_EQ(copied["copied_from"].asString(),"canonical-recovery");
    EXPECT_EQ(copied["coins_not_copied"].asDouble(),0.0);
    EXPECT_TRUE(copied["encrypted"].asBool());
    EXPECT_TRUE(copied["mnemonic_exportable"].asBool()) << "the words came along";
    EXPECT_EQ(copied["first_address"].asString(),f.f.funding_address);
    EXPECT_TRUE(WalletService::AcquireWalletUse(f.wallet)->Wallet().isWalletLocked());
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet("canonical-fixture-pass",0);
    EXPECT_EQ(WalletService::AcquireWalletUse(f.wallet)->Wallet().loadAuthoritativeBip39Mnemonic()->mnemonic,
        kV3RestoreMnemonic);
    (void)FinishRestore(f,name);
    EXPECT_NEAR(RestoredTotal(f,name),total,1e-8);
    ExpectPrivateAccount(f,name);

    // The old wallet: every row as before, and both are followed from here on.
    OpenWallet(f,"canonical-recovery","canonical-fixture-pass");
    EXPECT_EQ(WalletRows(f),before);
    EXPECT_EQ(LegacyBalanceReply(f)["wallet_scope"].asString(),"legacy_transparent_only");
    mined+=f.MineToWallet();
    std::string error;
    ASSERT_EQ(f.wallet->RecoverActiveWalletFromCanonicalSource(&error),
        WalletService::CanonicalRecovery::AppliedPrefix) << error;
    EXPECT_NEAR(RestoredTotal(f,"canonical-recovery"),0.01+double(mined)/1e8,1e-8);
    OpenWallet(f,name,"canonical-fixture-pass");
    (void)FinishRestore(f,name);
    EXPECT_NEAR(RestoredTotal(f,name),0.01+double(mined)/1e8,1e-8);
    f.wallet->Stop();
}

// Many old wallets have no words at all: their seed is copied itself. The copy
// knows every address that the old one gave out, however far apart the paid
// ones are.
TEST(WalletV3NativeRestore, OldWalletWithoutWordsIsCopiedWithAllItsAddresses) {
    CanonicalRecoveryFixture f(false,false);
    std::string receive,change;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        ASSERT_FALSE(use->Wallet().loadAuthoritativeBip39Mnemonic());
        for(int i=0;i<160;++i)receive=use->Wallet().getNewAddress();
        for(int i=0;i<150;++i)change=use->Wallet().getNewChangeAddress();
    }
    uint64_t mined=0;
    for(const auto& address:{receive,change}){f.receive_address=address;mined+=f.MineToWallet();}
    NativeV3IndexScope v3(f,"v3-copy-seed-index");
    BecomeOldWallet(f);
    ASSERT_NEAR(RestoredTotal(f,"canonical-recovery"),double(mined)/1e8,1e-8);
    const char* name="copy-without-words";
    EXPECT_EQ(CopyOpenWallet(f,name,"typed-by-mistake")["error_code"].asString(),"wallet_has_no_password");
    const auto copied=CopyOpenWallet(f,name,"");
    ExpectRestoredOnV3(f,copied,name);
    EXPECT_EQ(copied["coins_not_copied"].asDouble(),0.0);
    EXPECT_FALSE(copied["encrypted"].asBool());
    EXPECT_FALSE(copied["mnemonic_exportable"].asBool());
    EXPECT_FALSE(copied["backup_required"].asBool()) << "there are no words to write down";
    EXPECT_TRUE(WalletService::AcquireWalletUse(f.wallet)->Wallet().isAddressMine(receive));
    EXPECT_TRUE(WalletService::AcquireWalletUse(f.wallet)->Wallet().isAddressMine(change));
    (void)FinishRestore(f,name);
    EXPECT_NEAR(RestoredTotal(f,name),double(mined)/1e8,1e-8);
    ExpectPrivateAccount(f,name);
    f.wallet->Stop();
}

// Coins that the seed does not give (imported keys, contracts) stay in the old
// wallet, and the reply says how much that is.
TEST(WalletV3NativeRestore, CoinsThatTheSeedDoesNotGiveAreReported) {
    CanonicalRecoveryFixture f(true,true);
    (void)f.PrepareFundedHistoricalWallet();
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-copy-foreign-index");
    BecomeOldWallet(f);
    const auto first=CopyOpenWallet(f,"copy-first");
    ASSERT_TRUE(first["success"].asBool()) << first.toStyledString();
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet("canonical-fixture-pass",0);
    (void)FinishRestore(f,"copy-first");
    std::string quantum;
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);auto lease=use->Wallet().AcquireDatabaseLease();
        sqlite3_stmt* q=nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(lease->Database(),
            "SELECT address FROM native_v3_p2mr_pool WHERE idx=7",-1,&q,nullptr),SQLITE_OK);
        ASSERT_EQ(sqlite3_step(q),SQLITE_ROW);
        const auto decoded=DecodeWitnessAddress(reinterpret_cast<const char*>(sqlite3_column_text(q,0)),"rdin");
        sqlite3_finalize(q);
        ASSERT_TRUE(decoded.is_valid);quantum=util::hex(decoded.script_pubkey);
    }
    ASSERT_TRUE(quantum.starts_with("5320")) << quantum;
    // The P2MR address that the seed gives at an index.
    const auto p2mr=[&](uint32_t index) {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        const auto key=use->Wallet().DeriveV7Bip32Material(0,0,index);
        OrchardAdmissionFixture::Require(key.has_value());
        const auto pair=wallet::pq::DerivePQKeypair(key->private_key,key->chain_code,0);
        return util::hex(wallet::BuildP2MRScriptPubKey(wallet::pq::ComputeSingleLeafMerkleRoot(
            consensus::pq::SCHEME_ID_ML_DSA_65,pair.pubkey())));
    };
    ASSERT_EQ(p2mr(7),quantum);
    // The recovery looks at 40 of them, and at more after each used one: here
    // at 100, 220, 460 and 940.
    const std::map<char,std::string> later{{'1',p2mr(39)},{'2',p2mr(99)},{'3',p2mr(219)},{'4',p2mr(459)},{'5',p2mr(940)}};
    OpenWallet(f,"canonical-recovery","canonical-fixture-pass");
    const auto add=[&](char id,const std::string& script,int64_t amount) {
        LegacyWalletSql(f,"INSERT INTO utxos(wallet_id,txid,vout,address,amount,script_pubkey,height,is_coinbase,is_spent) "
            "SELECT wallet_id,'"+std::string(64,id)+"',0,address,"+std::to_string(amount)+",'"+script+"',101,0,0 "
            "FROM utxos ORDER BY id LIMIT 1");
    };
    add('a',quantum,400000000);                          // the seed's own P2MR address
    add('b',"5120"+std::string(64,'c'),250000000);       // an imported key
    add('c',"5320"+std::string(64,'d'),50000000);        // a P2MR contract
    for(const auto& [id,script]:later)add(id,script,id=='5'?25000000:700000000);
    add('d',"5120"+std::string(64,'e'),900000000);       // an imported key
    // These two have only been used in the past.
    LegacyWalletSql(f,"UPDATE utxos SET is_spent=1 WHERE txid IN('"+std::string(64,'2')+"','"+std::string(64,'d')+"')");
    const auto second=CopyOpenWallet(f,"copy-second");
    ASSERT_TRUE(second["success"].asBool()) << second.toStyledString();
    EXPECT_NEAR(second["coins_not_copied"].asDouble(),3.25,1e-9);
    f.wallet->Stop();
}

// What cannot be copied is refused before anything changes.
TEST(WalletV3NativeRestore, RefusedCopyChangesNothing) {
    CanonicalRecoveryFixture f(true,true);
    (void)f.PrepareFundedHistoricalWallet();
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-copy-refused-index");
    const auto refused=[&](const din::Json& reply,const char* code) {
        EXPECT_FALSE(reply["success"].asBool()) << reply.toStyledString();
        EXPECT_FALSE(reply["error"].asString().empty()) << reply.toStyledString();
        if(*code)EXPECT_EQ(reply["error_code"].asString(),code) << reply.toStyledString();
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(use->Wallet().current(),"canonical-recovery");
        EXPECT_EQ(use->Wallet().listWallets().size(),1u);
    };
    refused(CopyOpenWallet(f,"copy"),"wallet_copy_not_needed");
    BecomeOldWallet(f);
    const auto before=WalletRows(f);
    refused(CopyOpenWallet(f,"copy","not-the-password"),"wallet_password_wrong");
    refused(CopyOpenWallet(f,"copy",""),"wallet_password_wrong");
    refused(CopyOpenWallet(f,"canonical-recovery"),"");
    {
        ExecutionContext ctx;ctx.daemon=&f.context;
        din::Json params;params["name"]="copy";params["from_open_wallet"]=true;
        params["mnemonic"]=kV3RestoreMnemonic;params["password"]="canonical-fixture-pass";
        refused(rpc_context_wallet_restore(ctx,params),"wallet_copy_with_words");
    }
    // A wallet file under that name that the list does not know stays as it is.
    const auto unlisted=f.f.path/"wallet-runtime"/"wallets"/"wallet_copy.db";
    ASSERT_FALSE(std::filesystem::exists(unlisted));
    std::ofstream(unlisted) << "another wallet";
    WalletService::AcquireWalletUse(f.wallet)->Wallet().unlockWallet("canonical-fixture-pass",0);
    refused(CopyOpenWallet(f,"copy"),"");
    EXPECT_FALSE(WalletService::AcquireWalletUse(f.wallet)->Wallet().isWalletLocked());
    std::stringstream kept;kept << std::ifstream(unlisted).rdbuf();
    EXPECT_EQ(kept.str(),"another wallet");
    std::filesystem::remove(unlisted);
    EXPECT_EQ(WalletRows(f),before);
    // An old wallet whose addresses belong to another seed.
    LegacyWalletSql(f,"UPDATE addresses SET address='rdin1other' WHERE account=0 AND change=0 AND idx=0");
    refused(CopyOpenWallet(f,"copy"),"wallet_copy_other_addresses");
    f.wallet->Stop();
}

// A copy that fails half-way is taken away again, and the old wallet is open.
TEST(WalletV3NativeRestore, UnfinishedCopyIsTakenAway) {
    CanonicalRecoveryFixture f(true,true);
    (void)f.PrepareFundedHistoricalWallet();
    (void)f.MineToWallet();
    NativeV3IndexScope v3(f,"v3-copy-unfinished-index");
    BecomeOldWallet(f);
    const double total=RestoredTotal(f,"canonical-recovery");
    // New wallets get a schema in which the sixth change address fails.
    const auto folder=f.f.path/"wallet-runtime";
    ASSERT_TRUE(std::filesystem::exists(folder/"wallets"/"wallet_canonical-recovery.db"));
    const auto schema=std::filesystem::path(__FILE__).parent_path().parent_path().parent_path()/
        "resources"/"schema"/"wallet_schema.sql";
    std::filesystem::create_directories(folder/"schema");
    std::filesystem::copy_file(schema,folder/"schema"/"wallet_schema.sql");
    std::ofstream(folder/"schema"/"wallet_schema.sql",std::ios::app)
        << "\nCREATE TRIGGER copy_fails BEFORE INSERT ON addresses WHEN NEW.change=1 AND NEW.idx=5 "
           "BEGIN SELECT RAISE(ABORT,'test: no more addresses'); END;\n";
    const auto failed=CopyOpenWallet(f,"half-copy");
    EXPECT_FALSE(failed["success"].asBool()) << failed.toStyledString();
    EXPECT_NE(failed["error"].asString().find("change address 5 is unavailable"),std::string::npos) << failed.toStyledString();
    {
        auto use=WalletService::AcquireWalletUse(f.wallet);
        EXPECT_EQ(use->Wallet().current(),"canonical-recovery");
        EXPECT_EQ(use->Wallet().listWallets().size(),1u);
        use->Wallet().unlockWallet("canonical-fixture-pass",0);
    }
    for(const auto& file:std::filesystem::directory_iterator(folder/"wallets"))
        EXPECT_EQ(file.path().filename().string().find("half-copy"),std::string::npos) << file.path();
    EXPECT_NEAR(RestoredTotal(f,"canonical-recovery"),total,1e-8);
    std::filesystem::remove(folder/"schema"/"wallet_schema.sql");
    const auto copied=CopyOpenWallet(f,"half-copy");
    EXPECT_TRUE(copied["success"].asBool()) << "the name is free again: " << copied.toStyledString();
    f.wallet->Stop();
}

} // namespace dinero
