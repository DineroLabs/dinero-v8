// When a payment leaves the wallet's list: mined, or never to be mined, both
// only this deep in the chain. The chain's findings are synthetic rows here.
class WalletFinishedPayments : public WalletRequestOwner {
protected:
    static constexpr int kSpent=50;
    static std::string Id(const dinero::UnsignedTransaction& p) {return p.tx.GetTxid().AsUint256().GetHex();}
    // A payment of two coins that only this test uses.
    dinero::UnsignedTransaction coins(char digit) {
        auto input=payment();const auto txid=dinero::uint256::FromHexUnsafe(std::string(63,'0')+digit);
        for(size_t i=0;i<input.selected_utxos.size();++i) {
            input.selected_utxos[i].txid=txid;input.tx.vin[i].prevout=dinero::TxOutPoint(dinero::TxId(txid),input.selected_utxos[i].vout);
        }
        return input;
    }
    void listed(const dinero::UnsignedTransaction& p,std::optional<dinero::PendingPaymentIntent> intent={}) {
        for(const auto& c:p.selected_utxos)fund(c);
        if(sealed_)at(0,false); // The marker is not a receipt that a new payment could keep.
        auto& w=service->get();
        const auto r=dinero::SignAndStageWalletPayment(w,dinero::CaptureWalletSigningIdentity(w,"owner"),p,
            intent?*intent:dinero::PendingPaymentIntent{modern_address,p.tx.vout[0].value.GetUna(),"rent"});
        if(!r.success)throw std::runtime_error(r.error);
    }
    sqlite3* db() {return service->get().getCurrentDatabase();}
    // The wallet has read the chain up to this block.
    void at(int height,bool valid=true) {
        if(!sealed_) {
            sql(db(),"ALTER TABLE wallet_meta ADD COLUMN runtime_ordinary_receipt BLOB");
            sql(db(),"ALTER TABLE wallet_meta ADD COLUMN runtime_ordinary_invalid INTEGER NOT NULL DEFAULT 0");sealed_=true;
        }
        sql(db(),"UPDATE wallet_meta SET runtime_ordinary_receipt="+std::string(valid?"X'0102'":"NULL")+",runtime_ordinary_invalid="+(valid?"0":"1"));
        sql(db(),"INSERT OR REPLACE INTO tip(rowid,height) VALUES(1,"+std::to_string(height)+")");
    }
    void spent(const dinero::CanonicalWalletUTXO& c,const std::string& by,int height=kSpent) {
        sql(db(),"UPDATE utxos SET is_spent=1,spent_txid='"+by+"',spent_height="+std::to_string(height)+
            " WHERE txid='"+c.GetTxIdHex()+"' AND vout="+std::to_string(c.vout));
    }
    void missing(const std::string& txid) {sql(db(),"DELETE FROM utxos WHERE txid='"+txid+"'");}
    size_t release(const std::set<std::string>& dropped_rewards={}) {
        auto lease=service->get().AcquireDatabaseLease();const auto pin=lease->CopyRecoverySeed(lease->Session());
        std::vector<dinero::uint256> ids;const auto count=lease->ReleaseFinishedPayments(*pin,dropped_rewards,&ids);
        dead.clear();for(const auto& id:ids)dead.insert(id.GetHex());return count;
    }
    std::vector<std::string> list() {
        std::vector<std::string> ids;for(const auto& p:service->get().getPendingPayments())ids.push_back(p.txid);return ids;
    }
    bool held(const dinero::CanonicalWalletUTXO& c) {return service->get().isUTXOLocked(c.GetTxIdHex(),c.vout);}
    dinero::WalletManager::TransactionInfo history(const std::string& txid) {
        for(const auto& row:service->get().getTransactionHistory())if(row.txid==txid)return row;
        throw std::runtime_error("no history row");
    }
    const std::string other=std::string(63,'0')+"f";
    std::set<std::string> dead; // Of the last release: what the pool must drop too.
private:
    bool sealed_=false;
};
TEST_F(WalletFinishedPayments, AnotherPaymentThatTookACoinFreesTheOthersOnlyWhenDeep) {
    const auto lost=coins('1'),waiting=coins('2');listed(lost);listed(waiting);
    spent(lost.selected_utxos[0],other);
    at(kSpent+98);EXPECT_EQ(release(),0u);EXPECT_EQ(list().size(),2u);EXPECT_TRUE(held(lost.selected_utxos[1])); // 99 deep.
    EXPECT_TRUE(dinero::WalletManager::HasUnminedOutgoing(db()));EXPECT_FALSE(history(Id(lost)).expired);
    at(kSpent+99);EXPECT_EQ(release(),1u);EXPECT_EQ(list(),std::vector<std::string>{Id(waiting)});EXPECT_EQ(dead,std::set<std::string>{Id(lost)});
    EXPECT_FALSE(held(lost.selected_utxos[1]));EXPECT_TRUE(held(waiting.selected_utxos[0]));EXPECT_TRUE(held(waiting.selected_utxos[1]));
    const auto row=history(Id(lost));EXPECT_TRUE(row.expired);EXPECT_EQ(row.label,"rent");EXPECT_FALSE(history(Id(waiting)).expired);
    EXPECT_EQ(count(db(),"wallet_meta WHERE runtime_ordinary_receipt=X'0102' AND runtime_ordinary_invalid=0"),1);
    EXPECT_EQ(release(),0u);
    // It is the same after the wallet was opened again.
    auto& w=service->get();w.open("owner");w.unlockWallet("historical-rpc",0);
    EXPECT_EQ(list(),std::vector<std::string>{Id(waiting)});EXPECT_FALSE(held(lost.selected_utxos[1]));EXPECT_TRUE(history(Id(lost)).expired);
    // Nothing that can still be mined is left once the other one is mined too.
    ASSERT_TRUE(w.confirmTransaction(Id(waiting),kSpent));EXPECT_FALSE(dinero::WalletManager::HasUnminedOutgoing(db()));
}
TEST_F(WalletFinishedPayments, AMinedPaymentLeavesTheListWhenDeep) {
    const auto mined=coins('1');listed(mined);ASSERT_TRUE(service->get().confirmTransaction(Id(mined),kSpent));
    for(const auto& c:mined.selected_utxos)spent(c,Id(mined));
    at(kSpent+98);EXPECT_EQ(release(),0u);EXPECT_EQ(list().size(),1u);
    at(kSpent+99);EXPECT_EQ(release(),1u);EXPECT_TRUE(list().empty());EXPECT_TRUE(dead.empty());
    const auto row=history(Id(mined));EXPECT_FALSE(row.expired);EXPECT_EQ(row.label,"rent");EXPECT_EQ(row.address,modern_address);
    const auto next=coins('2');listed(next);EXPECT_EQ(list(),std::vector<std::string>{Id(next)}); // The emptied list takes new ones.
}
TEST_F(WalletFinishedPayments, ACoinThatIsNotThereIsLostOnlyIfItsBlockIsKnownToBeGone) {
    const auto lost=coins('1');listed(lost);missing(lost.selected_utxos[0].GetTxIdHex());at(1000);
    EXPECT_EQ(release(),0u);EXPECT_EQ(release({other}),0u);EXPECT_EQ(list().size(),1u);EXPECT_FALSE(history(Id(lost)).expired);
    EXPECT_EQ(release({lost.selected_utxos[0].GetTxIdHex()}),1u);EXPECT_TRUE(list().empty());EXPECT_TRUE(history(Id(lost)).expired);
}
TEST_F(WalletFinishedPayments, ACoinOnTheChainIsNotLostBecauseOfAnOldFinding) {
    const auto waiting=coins('1');listed(waiting);at(1000); // Its block came back: the coin is there.
    EXPECT_EQ(release({waiting.selected_utxos[0].GetTxIdHex()}),0u);EXPECT_EQ(list().size(),1u);
}
TEST_F(WalletFinishedPayments, AMinedPaymentIsNeverALostOne) {
    const auto mined=coins('1');listed(mined);ASSERT_TRUE(service->get().confirmTransaction(Id(mined),kSpent));
    const auto reward=mined.selected_utxos[0].GetTxIdHex();missing(reward);at(kSpent+98);
    EXPECT_EQ(release({reward}),0u);EXPECT_EQ(list().size(),1u);
    at(kSpent+99);EXPECT_EQ(release({reward}),1u);EXPECT_FALSE(history(Id(mined)).expired);
}
TEST_F(WalletFinishedPayments, WhatALostPaymentWouldHavePaidBackIsLostToo) {
    // The second payment uses what the first one pays, and is first in the list.
    const auto first=coins('1');auto second=coins('2');
    auto change=second.selected_utxos[1];change.txid=first.tx.GetTxid().AsUint256();change.vout=0;change.value=first.tx.vout[0].value;change.spk=first.tx.vout[0].scriptPubKey;
    second.selected_utxos[1]=change;second.tx.vin[1].prevout=dinero::TxOutPoint(dinero::TxId(change.txid),0);
    second.tx.vout[0].value=dinero::AmountUna::Una(second.selected_utxos[0].value.GetUna()+change.value.GetUna()-second.fee);
    listed(second);listed(first);missing(change.GetTxIdHex());ASSERT_EQ(list(),(std::vector<std::string>{Id(second),Id(first)}));
    at(kSpent+99);EXPECT_EQ(release(),0u); // The first may still be mined, and then the second.
    spent(first.selected_utxos[0],other);EXPECT_EQ(release(),2u);EXPECT_EQ(dead,(std::set<std::string>{Id(first),Id(second)}));
    EXPECT_FALSE(held(second.selected_utxos[0]));EXPECT_TRUE(history(Id(first)).expired);EXPECT_TRUE(history(Id(second)).expired);
}
TEST_F(WalletFinishedPayments, ALaterPaymentOfALostOneIsRecognisedInALaterPass) {
    const auto first=coins('1');listed(first);spent(first.selected_utxos[0],other);at(kSpent+99);ASSERT_EQ(release(),1u);
    auto second=coins('2');auto& change=second.selected_utxos[1];change.txid=first.tx.GetTxid().AsUint256();change.vout=0;
    second.tx.vin[1].prevout=dinero::TxOutPoint(dinero::TxId(change.txid),0);
    listed(second);missing(change.GetTxIdHex());at(kSpent+99);EXPECT_EQ(release(),1u);EXPECT_TRUE(list().empty());
}
TEST_F(WalletFinishedPayments, PaymentsOfAPoolAVaultOrASwapStay) {
    const auto mined=coins('1');listed(mined,request());ASSERT_TRUE(service->get().confirmTransaction(Id(mined),kSpent));
    at(1000);EXPECT_EQ(release(),0u);EXPECT_EQ(list(),std::vector<std::string>{Id(mined)});ASSERT_TRUE(find(request()));
}
TEST_F(WalletFinishedPayments, NothingIsJudgedFromRowsThatAreNotCurrent) {
    const auto receipt=[&]{return service->get().AcquireDatabaseLease()->PublicRowsReceipt();};
    const auto lost=coins('1');listed(lost);spent(lost.selected_utxos[0],other);
    EXPECT_EQ(release(),0u);EXPECT_TRUE(receipt().empty()); // This wallet has no receipt at all yet.
    at(1000,false);EXPECT_EQ(release(),0u);EXPECT_EQ(list().size(),1u);EXPECT_TRUE(receipt().empty());
    sql(db(),"UPDATE wallet_meta SET runtime_ordinary_receipt=X'0102'");EXPECT_TRUE(receipt().empty()); // Marked as invalid.
    at(1000);EXPECT_EQ(receipt(),"\x01\x02");EXPECT_EQ(release(),1u);
}
TEST_F(WalletFinishedPayments, AFailedWriteChangesNothing) {
    const auto lost=coins('1');listed(lost);spent(lost.selected_utxos[0],other);at(1000);
    sql(db(),dinero::WalletManager::kExpiredPaymentTable);
    sql(db(),"CREATE TRIGGER refuse_expired BEFORE INSERT ON orchard_expired_v1 BEGIN SELECT RAISE(ABORT,'finished payment fixture'); END");
    const auto stored=envelope(db());EXPECT_THROW(release(),std::runtime_error);
    EXPECT_EQ(envelope(db()),stored);EXPECT_EQ(list().size(),1u);EXPECT_FALSE(history(Id(lost)).expired);
    sql(db(),"DROP TRIGGER refuse_expired");EXPECT_EQ(release(),1u);
}
TEST_F(WalletFinishedPayments, APaymentTooLargeForABlockFreesItsCoins) {
    // Nothing refused such a payment before it was stored. No block can take it.
    struct Restore {dinero::ChainParams before=dinero::Params();~Restore(){dinero::MutableParams()=before;}} restore;
    auto large=coins('1');const auto small=coins('2');const auto coin=large.selected_utxos[1];
    for(uint32_t vout=100;vout<1040;++vout) {
        large.selected_utxos.push_back(coin);large.selected_utxos.back().vout=vout;
        large.tx.vin.push_back(large.tx.vin[1]);large.tx.vin.back().prevout.vout=vout;
    }
    large.tx.vout[0].value=dinero::AmountUna::Una(large.tx.vout[0].value.GetUna()+940*coin.value.GetUna());
    listed(large);listed(small);
    ASSERT_GT(service->get().getPendingPayments()[0].signed_body.size(),100000u);
    dinero::SelectParams(dinero::Chain::REGTEST);
    dinero::MutableParams().orchard_activation_height=101;dinero::MutableParams().orchard_branch_id=0x12345678;
    at(199);EXPECT_EQ(release(),0u);EXPECT_TRUE(held(coin));EXPECT_EQ(list().size(),2u); // The limit is 99 blocks old.
    at(200);EXPECT_EQ(release(),1u);EXPECT_EQ(dead,std::set<std::string>{Id(large)});EXPECT_EQ(list(),std::vector<std::string>{Id(small)});
    EXPECT_FALSE(held(coin));EXPECT_FALSE(held(large.selected_utxos.back()));EXPECT_TRUE(held(small.selected_utxos[0]));
    EXPECT_TRUE(history(Id(large)).expired);EXPECT_FALSE(history(Id(small)).expired);
}
TEST_F(WalletFinishedPayments, ThePrivateFindingsCountOnceTheSwitchIsDeep) {
    // The private side lets go of an old-format deposit ten blocks after the
    // switch. A shorter branch may still mine it, and then what it paid back.
    struct Restore {dinero::ChainParams before=dinero::Params();~Restore(){dinero::MutableParams()=before;}} restore;
    const auto waiting=coins('1');listed(waiting);const auto deposit=waiting.selected_utxos[0].GetTxIdHex();missing(deposit);at(0);
    sql(db(),dinero::WalletManager::kExpiredPaymentTable);
    sql(db(),"INSERT INTO orchard_expired_v1(operation_id,account,shield,txid) VALUES(X'"+std::string(64,'7')+"',0,1,'"+deposit+"')");
    dinero::SelectParams(dinero::Chain::MAINNET);
    const int start=int(dinero::consensus::kDineroMainnetHeight);
    for(const int height:{start-1,start+10,start+98}){at(height);EXPECT_EQ(release(),0u)<<height;EXPECT_EQ(list().size(),1u);EXPECT_TRUE(held(waiting.selected_utxos[1]));}
    at(start+99);EXPECT_EQ(release(),1u);EXPECT_TRUE(list().empty());EXPECT_FALSE(held(waiting.selected_utxos[1]));
}
