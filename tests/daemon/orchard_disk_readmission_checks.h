#pragma once
#include "mempool/mempool_persistence.h"
#include <fstream>
#include <iterator>
namespace dinero {
namespace {
std::vector<uint8_t> ReadRetainedPoolFile(const std::filesystem::path& path) {
    std::ifstream in(path,std::ios::binary);
    if(!in.good())throw std::runtime_error("retained pool fixture read");
    return {std::istreambuf_iterator<char>(in),{}};
}
void WriteRetainedPoolFile(const std::filesystem::path& path,const std::vector<uint8_t>& bytes) {
    std::ofstream out(path,std::ios::binary|std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());out.close();
    if(!out.good())throw std::runtime_error("retained pool fixture write");
}
std::vector<std::vector<uint8_t>> SavedPoolBodies(const std::filesystem::path& path) {
    std::vector<std::vector<uint8_t>> bodies;
    for(auto& entry:MempoolPersistence::load(path.string()))bodies.push_back(std::move(entry.tx_bytes));
    return bodies;
}
}
TEST(OrchardDiskReadmission, UnavailableFamilyOrOwnerPreservesOriginal) {
    auto name=(std::filesystem::temp_directory_path()/"orchard_disk_refusal_XXXXXX").string();ASSERT_NE(mkdtemp(name.data()),nullptr);
    struct Cleanup {std::filesystem::path p;~Cleanup(){std::error_code ec;std::filesystem::remove_all(p,ec);}} cleanup{name};
    const auto wire=ReadRetainedPoolFile(std::filesystem::path(DINERO_WALLET_RAW_FIXTURES)/"candidate-envelope.bin");
    ASSERT_GT(wire.size(),253u);ASSERT_LT(wire.size(),65536u);
    // Actual v1 file framing with one canonical fixture body and twenty opaque
    // metadata bytes. The persistence reader checks framing before admission.
    std::vector<uint8_t> bytes{'M','E','M','P','O','O','L','V',1,0,0,0,1,0xfd};
    bytes.push_back(uint8_t(wire.size()));bytes.push_back(uint8_t(wire.size()>>8));
    bytes.insert(bytes.end(),wire.begin(),wire.end());bytes.insert(bytes.end(),20,0);
    const auto path=std::filesystem::path(name)/"mempool.dat";WriteRetainedPoolFile(path,bytes);
    const auto parsed=MempoolPersistence::load(path.string());ASSERT_EQ(parsed.size(),1u);EXPECT_EQ(parsed[0].tx_bytes,wire);
    Mempool pool(nullptr);EXPECT_FALSE(pool.loadFromDisk(path.string()));EXPECT_EQ(pool.size(),0u);
    EXPECT_EQ(ReadRetainedPoolFile(path),bytes);EXPECT_FALSE(pool.loadFromDisk(path.string()));EXPECT_EQ(ReadRetainedPoolFile(path),bytes);
    // A save is not refused. It writes the body again, or puts a file aside that this build cannot read.
    ASSERT_TRUE(pool.saveToDisk(path.string()));const auto aside=path.string()+".unreadable";
    if(std::filesystem::exists(aside)){EXPECT_EQ(ReadRetainedPoolFile(aside),bytes);EXPECT_TRUE(SavedPoolBodies(path).empty());}
    else EXPECT_EQ(SavedPoolBodies(path),std::vector<std::vector<uint8_t>>{wire});
}
TEST(OrchardDiskReadmission, AnUnreadableFileIsPutAsideAndSavingGoesOn) {
    auto name=(std::filesystem::temp_directory_path()/"orchard_disk_unreadable_XXXXXX").string();ASSERT_NE(mkdtemp(name.data()),nullptr);
    struct Cleanup {std::filesystem::path p;~Cleanup(){std::error_code ec;std::filesystem::remove_all(p,ec);}} cleanup{name};
    const auto path=std::filesystem::path(name)/"mempool.dat";const std::vector<uint8_t> torn{'M','E','M','P','O'};
    WriteRetainedPoolFile(path,torn);Mempool pool(nullptr);
    EXPECT_FALSE(pool.loadFromDisk(path.string()));EXPECT_EQ(ReadRetainedPoolFile(path),torn);
    ASSERT_TRUE(pool.saveToDisk(path.string()));EXPECT_EQ(ReadRetainedPoolFile(path.string()+".unreadable"),torn);
    EXPECT_TRUE(SavedPoolBodies(path).empty());EXPECT_TRUE(pool.loadFromDisk(path.string()));
}
#ifdef DINERO_TEST_ORCHARD_ORIGIN
TEST(OrchardDiskReadmission, ValidMixedFileReopenAndIdempotentRetry) {
    CanonicalPoolFixture f;const auto block=f.Build();ASSERT_TRUE(block);auto& pool=f.f.ingress->mempool();
    const auto historical=CanonicalPoolSurvivor(f);ASSERT_TRUE(f.f.ingress->SubmitBody(historical,TxOrigin::INTERNAL).accepted());
    const auto shield=block->Transactions()[1];const auto shield_id=shield.GetTxid().AsUint256();
    auto typed=pool.getMempoolEntry(shield_id);auto legacy=pool.getMempoolEntry(historical.GetTxid().AsUint256());ASSERT_TRUE(typed);ASSERT_TRUE(legacy);
    // Deliberately unrelated persisted metadata cannot override actual fees or height.
    typed->fee=1;typed->height=0;legacy->fee=1;legacy->height=0;
    const auto path=f.f.path/"mixed-recovery.dat";
    ASSERT_TRUE(MempoolPersistence::save({*legacy,*typed},path.string()));const auto original=ReadRetainedPoolFile(path);
    pool.clear();unsigned relayed=0;pool.setTxBroadcastCallback([&](const uint256&){++relayed;});
    ASSERT_TRUE(pool.loadFromDisk(path.string()));EXPECT_EQ(pool.size(),2u);EXPECT_EQ(relayed,0u);
    ASSERT_TRUE(pool.getMempoolEntry(shield_id));EXPECT_EQ(pool.getMempoolEntry(shield_id)->tx.Serialize(),shield.Serialize());
    EXPECT_EQ(pool.getMempoolEntry(shield_id)->fee,*shield.ExplicitFee());EXPECT_EQ(pool.getMempoolEntry(shield_id)->height,101u);
    EXPECT_EQ(ReadRetainedPoolFile(path),original);ASSERT_TRUE(pool.loadFromDisk(path.string()));EXPECT_EQ(pool.size(),2u);
    pool.clear();f.f.db.close();ASSERT_EQ(f.f.db.init(f.f.path),Status::Ok);
    ASSERT_TRUE(pool.loadFromDisk(path.string()));EXPECT_EQ(pool.size(),2u);EXPECT_EQ(relayed,0u);
    EXPECT_TRUE(pool.saveToDisk(path.string()));std::filesystem::remove(path);
}
TEST(OrchardDiskReadmission, MissingSelectedOwnerAndChangedRetryRemainRetained) {
    CanonicalPoolFixture f;const auto block=f.Build();ASSERT_TRUE(block);auto& pool=f.f.ingress->mempool();
    const auto shield=block->Transactions()[1];const auto id=shield.GetTxid().AsUint256();const auto entry=pool.getMempoolEntry(id);ASSERT_TRUE(entry);
    const auto path=f.f.path/"owned-recovery.dat";ASSERT_TRUE(MempoolPersistence::save({*entry},path.string()));const auto original=ReadRetainedPoolFile(path);
    pool.clear();f.f.service->setChainDB(nullptr);
    EXPECT_FALSE(pool.loadFromDisk(path.string()));EXPECT_EQ(pool.size(),0u);EXPECT_EQ(ReadRetainedPoolFile(path),original);
    ASSERT_TRUE(MempoolPersistence::save({},path.string()));const auto empty=ReadRetainedPoolFile(path);
    EXPECT_FALSE(pool.loadFromDisk(path.string()));EXPECT_EQ(ReadRetainedPoolFile(path),empty);
    // What was read once is not lost by the changed file: a save writes it again.
    ASSERT_TRUE(pool.saveToDisk(path.string()));EXPECT_EQ(SavedPoolBodies(path),std::vector<std::vector<uint8_t>>{shield.Serialize()});
    f.f.service->setOwnedChainDB(f.f.database);
    ASSERT_TRUE(pool.loadFromDisk(path.string()));EXPECT_EQ(pool.size(),1u);EXPECT_EQ(pool.getMempoolEntry(id)->tx.Serialize(),shield.Serialize());
    EXPECT_TRUE(pool.saveToDisk(path.string()));std::filesystem::remove(path);
}
TEST(OrchardDiskReadmission, ARefusedPaymentIsTriedAgainWithTheSlowRepeat) {
    CanonicalPoolFixture f;const auto block=f.Build();ASSERT_TRUE(block);auto& pool=f.f.ingress->mempool();
    const auto shield=block->Transactions()[1];const auto id=shield.GetTxid().AsUint256();const auto entry=pool.getMempoolEntry(id);ASSERT_TRUE(entry);
    const auto path=f.f.path/"repeat-recovery.dat";ASSERT_TRUE(MempoolPersistence::save({*entry},path.string()));
    pool.clear();f.f.service->setChainDB(nullptr);EXPECT_FALSE(pool.loadFromDisk(path.string()));
    pool.keepSavedAt(path.string());ASSERT_TRUE(pool.refreshSaved());EXPECT_EQ(pool.size(),0u);
    EXPECT_EQ(SavedPoolBodies(path),std::vector<std::vector<uint8_t>>{shield.Serialize()});
    f.f.service->setOwnedChainDB(f.f.database);ASSERT_TRUE(pool.refreshSaved());EXPECT_TRUE(pool.hasTransaction(id));
    EXPECT_EQ(SavedPoolBodies(path),std::vector<std::vector<uint8_t>>{shield.Serialize()});std::filesystem::remove(path);
}
TEST(OrchardDiskReadmission, ARefusedPaymentKeepsItsCoinsInUse) {
    CanonicalPoolFixture f;const auto block=f.Build();ASSERT_TRUE(block);auto& pool=f.f.ingress->mempool();
    const auto shield=block->Transactions()[1];const auto entry=pool.getMempoolEntry(shield.GetTxid().AsUint256());ASSERT_TRUE(entry);
    const auto path=f.f.path/"refused-recovery.dat";ASSERT_TRUE(MempoolPersistence::save({*entry},path.string()));
    pool.clear();const auto rate=pool.getMinFeeRate();pool.setMinFeeRate(1e6);EXPECT_TRUE(pool.expectedToReturn().empty());
    EXPECT_FALSE(pool.loadFromDisk(path.string()));EXPECT_EQ(pool.size(),0u);
    ASSERT_EQ(pool.expectedToReturn().size(),1u);EXPECT_EQ(pool.expectedToReturn()[0].Serialize(),shield.Serialize());
    pool.setMinFeeRate(rate);pool.keepSavedAt(path.string());ASSERT_TRUE(pool.refreshSaved());
    EXPECT_EQ(pool.size(),1u);EXPECT_TRUE(pool.expectedToReturn().empty());std::filesystem::remove(path);
}
TEST(OrchardDiskReadmission, AnOwnPaymentIsSavedWhenItIsSent) {
    CanonicalPoolFixture f;const auto block=f.Build();ASSERT_TRUE(block);auto& pool=f.f.ingress->mempool();
    const auto shield=block->Transactions()[1];const auto id=shield.GetTxid().AsUint256();
    const auto path=f.f.path/"own-payment.dat";const auto other=CanonicalPoolSurvivor(f);
    pool.clear();ASSERT_TRUE(f.f.ingress->SubmitBody(other,TxOrigin::WALLET).accepted());
    EXPECT_FALSE(std::filesystem::exists(path))<<"nothing is written before the saved list was read";
    pool.clear();pool.keepSavedAt(path.string());
    ASSERT_TRUE(f.f.ingress->SubmitBody(other,TxOrigin::P2P).accepted());EXPECT_FALSE(std::filesystem::exists(path));
    ASSERT_TRUE(f.f.ingress->SubmitBody(shield,TxOrigin::WALLET).accepted());ASSERT_TRUE(pool.hasTransaction(id));
    EXPECT_EQ(SavedPoolBodies(path).size(),2u);std::filesystem::remove(path);
}
TEST(OrchardDiskReadmission, ConfirmedRefusalSurvivesUntilRealDisconnect) {
    CanonicalPoolFixture f;const auto block=f.Build();ASSERT_TRUE(block);auto& pool=f.f.ingress->mempool();
    const auto shield=block->Transactions()[1];const auto id=shield.GetTxid().AsUint256();const auto entry=pool.getMempoolEntry(id);ASSERT_TRUE(entry);
    const auto path=f.f.path/"reorg-recovery.dat";ASSERT_TRUE(MempoolPersistence::save({*entry},path.string()));const auto original=ReadRetainedPoolFile(path);
    ASSERT_TRUE(f.Submit(block->WireBytes()).accepted());EXPECT_EQ(pool.size(),0u);
    EXPECT_FALSE(pool.loadFromDisk(path.string()));EXPECT_EQ(pool.size(),0u);EXPECT_EQ(ReadRetainedPoolFile(path),original);
    // It keeps no other payment out of the file, and stays in it.
    ASSERT_TRUE(pool.saveToDisk(path.string()));EXPECT_EQ(SavedPoolBodies(path),std::vector<std::vector<uint8_t>>{shield.Serialize()});
    f.f.db.close();ASSERT_EQ(f.f.db.init(f.f.path),Status::Ok);
    EXPECT_FALSE(pool.loadFromDisk(path.string()));EXPECT_EQ(SavedPoolBodies(path),std::vector<std::vector<uint8_t>>{shield.Serialize()});
    {   // But not for ever: the chain is now more than a hundred blocks longer than when it was sent.
        auto old=*entry;old.height=0;const auto late=f.f.path/"old-payment.dat";ASSERT_GT(f.f.service->GetActiveTip()->height,100);
        ASSERT_TRUE(MempoolPersistence::save({old},late.string()));Mempool& same=pool;
        ASSERT_TRUE(same.saveToDisk(path.string()));ASSERT_TRUE(same.loadFromDisk(late.string()));
        ASSERT_TRUE(same.saveToDisk(late.string()));EXPECT_TRUE(SavedPoolBodies(late).empty());std::filesystem::remove(late);
    }
    ASSERT_TRUE(ShieldedStateStartupTestAccess::DisconnectBoundary(*f.f.service,f.f.service->GetActiveTip()));
    ASSERT_TRUE(pool.loadFromDisk(path.string()));EXPECT_EQ(pool.size(),1u);EXPECT_EQ(pool.getMempoolEntry(id)->tx.Serialize(),shield.Serialize());
    EXPECT_TRUE(pool.saveToDisk(path.string()));std::filesystem::remove(path);
}
#endif
} // namespace dinero
