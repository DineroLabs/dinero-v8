#include "wallet/runtime_replay_spool.h"
#include "wallet/runtime_replay_disk_membership.h"
#include "wallet/runtime_replay_index.h"
#include <gtest/gtest.h>
#include <fstream>
#include <random>
#include <set>

namespace dinero::wallet::detail {
struct RuntimeReplaySpoolTestAccess {
    static sqlite3* Handle(RuntimeReplaySpool& spool){return spool.db_.get();}
    static void AlterIndexWithValidStorageMac(RuntimeReplaySpool& spool){
        const auto row=spool.Next('i',RuntimeReplaySpool::Bytes{'i'});if(!row)throw std::runtime_error("missing test index");
        auto bytes=row->second;bytes.back()^=1;std::array<uint8_t,32> tag;
        {std::lock_guard guard(spool.mutex_);tag=spool.Tag(row->first,bytes);}
        sqlite3_stmt* statement=nullptr;auto* db=spool.db_.get();
        if(sqlite3_prepare_v2(db,"UPDATE records SET v=?1,tag=?2 WHERE k=?3",-1,&statement,nullptr)!=SQLITE_OK)
            throw std::runtime_error("test alteration prepare");
        sqlite3_bind_blob(statement,1,bytes.data(),int(bytes.size()),SQLITE_TRANSIENT);
        sqlite3_bind_blob(statement,2,tag.data(),int(tag.size()),SQLITE_TRANSIENT);
        sqlite3_bind_blob(statement,3,row->first.data(),int(row->first.size()),SQLITE_TRANSIENT);
        const int rc=sqlite3_step(statement);sqlite3_finalize(statement);
        if(rc!=SQLITE_DONE||spool.Get(row->first)!=bytes)throw std::runtime_error("test alteration failed");
    }
};
}
namespace {
using namespace dinero::wallet::detail;
using Bytes=RuntimeReplaySpool::Bytes;
using Membership=RuntimeReplayDiskMembership;
using Key=Membership::Key;
Key SingleBit(unsigned bit){Key k{};k[bit/8]=uint8_t(1u<<(7-bit%8));return k;}
Bytes Sequence(uint64_t sequence){Bytes k{'e'};for(unsigned i=0;i<8;++i){k.push_back(uint8_t(sequence));sequence>>=8;}return k;}
RuntimeReplayIndex::Key IndexSequence(uint64_t sequence){RuntimeReplayIndex::Key key{'n'};for(unsigned i=0;i<8;++i)key[i+1]=uint8_t(sequence>>(8*i));return key;}
TEST(RuntimeReplayIndex,DiskMetadataExceedsOldHistoryCeilingsWithBoundedPager){
    RuntimeReplaySpool spool({},true);RuntimeReplayIndex index(spool);
    Bytes value(16384,17);
    for(uint64_t i=0;i<4200;++i){value[0]=uint8_t(i);value[1]=uint8_t(i>>8);index.Set(IndexSequence(i),value);}
    EXPECT_LT(spool.UsageNow().pager_bytes,2*1024*1024);
    EXPECT_LT(spool.UsageNow().statement_bytes,65536);
    for(uint64_t i:{0,1,127,2047,2048,4199}){value[0]=uint8_t(i);value[1]=uint8_t(i>>8);EXPECT_EQ(index.Get(IndexSequence(i)),value);}
    EXPECT_FALSE(index.Get(IndexSequence(4200)));
    index.Set(IndexSequence(2048),Bytes{0,9,0});EXPECT_EQ(index.Get(IndexSequence(2048)),(Bytes{0,9,0}));
    index.Freeze();spool.Freeze();EXPECT_EQ(index.Get(IndexSequence(2048)),(Bytes{0,9,0}));
    EXPECT_THROW(index.Set(IndexSequence(4),Bytes{}),std::runtime_error);
}
TEST(RuntimeReplayIndex,EverySplitAndValueReplacementKeepExactKeys){
    RuntimeReplaySpool spool;RuntimeReplayIndex index(spool);RuntimeReplayIndex::Key zero{};
    index.Set(zero,Bytes{0});
    for(unsigned bit=0;bit<264;++bit){auto key=zero;key[bit/8]|=uint8_t(1u<<(7-bit%8));index.Set(key,Bytes{uint8_t(bit),uint8_t(bit>>8)});}
    for(unsigned bit=0;bit<264;++bit){auto key=zero;key[bit/8]|=uint8_t(1u<<(7-bit%8));EXPECT_EQ(index.Get(key),(Bytes{uint8_t(bit),uint8_t(bit>>8)}));}
    index.Set(zero,Bytes{});EXPECT_EQ(index.Get(zero),Bytes{});
    auto missing=zero;missing[0]=3;EXPECT_FALSE(index.Get(missing));
}
TEST(RuntimeReplayIndex,FailedCommitDoesNotPublishRootAndReMacCannotChangeMetadata){
    RuntimeReplaySpool spool;RuntimeReplayIndex index(spool);auto* db=RuntimeReplaySpoolTestAccess::Handle(spool);
    index.Set(IndexSequence(0),Bytes{1,2});
    sqlite3_commit_hook(db,[](void*){return 1;},nullptr);
    EXPECT_THROW(index.Set(IndexSequence(0),Bytes{3,4}),std::runtime_error);
    sqlite3_commit_hook(db,nullptr,nullptr);EXPECT_EQ(index.Get(IndexSequence(0)),(Bytes{1,2}));
    RuntimeReplaySpoolTestAccess::AlterIndexWithValidStorageMac(spool);
    EXPECT_THROW((void)index.Get(IndexSequence(0)),std::runtime_error);
}
TEST(RuntimeReplayIndex,MissingCommittedRowIsCorruptionNotAbsentKey){
    RuntimeReplaySpool spool;RuntimeReplayIndex index(spool);index.Set(IndexSequence(0),Bytes{1,2});
    ASSERT_EQ(sqlite3_exec(RuntimeReplaySpoolTestAccess::Handle(spool),"DELETE FROM records",nullptr,nullptr,nullptr),SQLITE_OK);
    EXPECT_THROW((void)index.Get(IndexSequence(0)),std::runtime_error);
}
TEST(RuntimeReplaySpool,OwnedCopiesCheckedWritesRollbackAndFreeze) {
    RuntimeReplaySpool spool;const Bytes key{1,0,2},value{0,9,0,8};
    EXPECT_FALSE(spool.Get(key));EXPECT_THROW(spool.Insert(key,value),std::runtime_error);
    {RuntimeReplaySpool::Batch batch(spool);spool.Insert(key,value);batch.Commit();}
    auto copy=spool.Get(key);ASSERT_TRUE(copy);EXPECT_EQ(*copy,value);
    {RuntimeReplaySpool::Batch batch(spool);spool.Insert(Bytes{3},Bytes{});EXPECT_THROW(spool.Insert(key,Bytes{4}),std::runtime_error);}
    EXPECT_FALSE(spool.Get(Bytes{3}));EXPECT_EQ(*spool.Get(key),value);
    copy->at(0)=42;EXPECT_EQ(*spool.Get(key),value);
    {RuntimeReplaySpool::Batch batch(spool);spool.Insert(Bytes{3},Bytes{});batch.Commit();}
    ASSERT_TRUE(spool.Get(Bytes{3}));EXPECT_TRUE(spool.Get(Bytes{3})->empty());
    spool.Freeze();EXPECT_THROW((RuntimeReplaySpool::Batch(spool)),std::runtime_error);
    EXPECT_THROW(spool.Insert(Bytes{4},value),std::runtime_error);EXPECT_EQ(*spool.Get(key),value);
}
TEST(RuntimeReplaySpool,ReadAndCommitFailuresReturnNoInventedData) {
    RuntimeReplaySpool spool;sqlite3* db=RuntimeReplaySpoolTestAccess::Handle(spool);
    {RuntimeReplaySpool::Batch batch(spool);spool.Insert(Bytes{1},Bytes{2});batch.Commit();}
    sqlite3_set_authorizer(db,[](void*,int action,const char*,const char*,const char*,const char*){return action==SQLITE_READ?SQLITE_DENY:SQLITE_OK;},nullptr);
    EXPECT_THROW((void)spool.Get(Bytes{1}),std::runtime_error);sqlite3_set_authorizer(db,nullptr,nullptr);
    EXPECT_EQ(*spool.Get(Bytes{1}),Bytes{2});
    sqlite3_commit_hook(db,[](void*){return 1;},nullptr);
    {RuntimeReplaySpool::Batch batch(spool);spool.Insert(Bytes{3},Bytes{4});EXPECT_THROW(batch.Commit(),std::runtime_error);}
    sqlite3_commit_hook(db,nullptr,nullptr);EXPECT_FALSE(spool.Get(Bytes{3}));EXPECT_EQ(*spool.Get(Bytes{1}),Bytes{2});
    {RuntimeReplaySpool::Batch batch(spool);spool.Insert(Bytes{3},Bytes{4});batch.Commit();}
    EXPECT_EQ(*spool.Get(Bytes{3}),Bytes{4});
}
TEST(RuntimeReplaySpool,FrozenReadViewsReleaseOnRefusalAndException) {
    RuntimeReplaySpool spool({},true);auto* db=RuntimeReplaySpoolTestAccess::Handle(spool);
    EXPECT_THROW((RuntimeReplaySpool::ReadBatch(spool)),std::runtime_error);
    {RuntimeReplaySpool::Batch batch(spool);spool.Insert(Bytes{1},Bytes{2});batch.Commit();}
    spool.Freeze();
    {
        RuntimeReplaySpool::ReadBatch view(spool);
        EXPECT_EQ(sqlite3_get_autocommit(db),0);EXPECT_EQ(*spool.Get(Bytes{1}),Bytes{2});
        EXPECT_THROW((RuntimeReplaySpool::ReadBatch(spool)),std::runtime_error);
        EXPECT_THROW(spool.Insert(Bytes{3},Bytes{4}),std::runtime_error);
    }
    EXPECT_EQ(sqlite3_get_autocommit(db),1);
    EXPECT_THROW(([&]{RuntimeReplaySpool::ReadBatch view(spool);throw std::runtime_error("caller refused");}()),std::runtime_error);
    EXPECT_EQ(sqlite3_get_autocommit(db),1);
    sqlite3_set_authorizer(db,[](void*,int action,const char*,const char*,const char*,const char*){
        return action==SQLITE_TRANSACTION?SQLITE_DENY:SQLITE_OK;
    },nullptr);
    EXPECT_THROW((RuntimeReplaySpool::ReadBatch(spool)),std::runtime_error);
    sqlite3_set_authorizer(db,nullptr,nullptr);
    EXPECT_EQ(sqlite3_get_autocommit(db),1);
    {RuntimeReplaySpool::ReadBatch view(spool);EXPECT_EQ(*spool.Get(Bytes{1}),Bytes{2});}
    EXPECT_EQ(sqlite3_get_autocommit(db),1);
}
TEST(RuntimeReplaySpool,LeftoversOfAKilledProcessAreRemovedAndNothingElse) {
    namespace fs=std::filesystem;
    struct Folder{fs::path path=fs::temp_directory_path()/("dinero-spool-leftovers-"+std::to_string(std::random_device{}()));
        Folder(){fs::create_directory(path);} ~Folder(){std::error_code ignored;fs::remove_all(path,ignored);}} folder;
    const auto make=[&](const std::string& name,std::initializer_list<const char*> files) {
        fs::create_directory(folder.path/name);
        for(const auto* file:files)std::ofstream(folder.path/name/file)<<"x";
        return folder.path/name;
    };
    const std::string hex(31,'0');
    // What a spool really leaves behind, copied while one is open.
    fs::path real;
    {
        RuntimeReplaySpool spool(folder.path);
        fs::path open;for(const auto& entry:fs::directory_iterator(folder.path))open=entry.path();
        ASSERT_FALSE(open.empty());
        real=folder.path/("dno-spool-"+hex+"f");fs::copy(open,real,fs::copy_options::recursive);
    }
    ASSERT_TRUE(fs::exists(real/"records.sqlite"));
    const std::vector<fs::path> gone{real,make("dno-spool-"+hex+"1",{}),
        make("dno-spool-"+hex+"2",{"records.sqlite","records.sqlite-journal","records.sqlite-wal","records.sqlite-shm"})};
    std::vector<fs::path> kept{make("dno-spool-"+hex+"3",{"records.sqlite","wallet.db"}),make("dno-spool-"+hex,{}),
        make("dno-spool-"+hex+"44",{}),make("dno-spool-"+hex+"G",{}),make("my-dno-spool-"+hex+"5",{}),make("wallets",{"records.sqlite"})};
    fs::create_directory(make("dno-spool-"+hex+"6",{})/"records.sqlite");kept.push_back(folder.path/("dno-spool-"+hex+"6"));
    std::ofstream(folder.path/("dno-spool-"+hex+"7"))<<"a file";kept.push_back(folder.path/("dno-spool-"+hex+"7"));
#ifndef _WIN32
    fs::create_directory_symlink(folder.path/"wallets",folder.path/("dno-spool-"+hex+"8"));kept.push_back(folder.path/("dno-spool-"+hex+"8"));
#endif
    EXPECT_EQ(RuntimeReplaySpool::RemoveLeftovers(folder.path),gone.size());
    for(const auto& path:gone)EXPECT_FALSE(fs::exists(path))<<path;
    for(const auto& path:kept)EXPECT_TRUE(fs::exists(path))<<path;
    EXPECT_TRUE(fs::exists(folder.path/"wallets"/"records.sqlite"));
    EXPECT_TRUE(fs::exists(kept[0]/"records.sqlite")&&fs::exists(kept[0]/"wallet.db"));
    EXPECT_EQ(RuntimeReplaySpool::RemoveLeftovers(folder.path),0u);
    EXPECT_EQ(RuntimeReplaySpool::RemoveLeftovers(folder.path/"not there"),0u);
}
TEST(RuntimeReplaySpool,ExplicitPagerBudgetIsBoundedAndLeavesDefaultUnchanged) {
    EXPECT_THROW((RuntimeReplaySpool({},false,0)),std::runtime_error);
    EXPECT_THROW((RuntimeReplaySpool({},false,RuntimeReplaySpool::MaximumPagerCacheKiB+1)),std::runtime_error);
    for(const int budget:{RuntimeReplaySpool::PagerCacheKiB,RuntimeReplaySpool::MaximumPagerCacheKiB}) {
        RuntimeReplaySpool spool({},true,budget);auto* db=RuntimeReplaySpoolTestAccess::Handle(spool);
        sqlite3_stmt* statement=nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db,"PRAGMA cache_size",-1,&statement,nullptr),SQLITE_OK);
        ASSERT_EQ(sqlite3_step(statement),SQLITE_ROW);EXPECT_EQ(sqlite3_column_int(statement,0),-budget);
        ASSERT_EQ(sqlite3_finalize(statement),SQLITE_OK);
        {RuntimeReplaySpool::Batch batch(spool);spool.Insert(Bytes{1},Bytes{2});batch.Commit();}
        spool.Freeze();EXPECT_EQ(*spool.Get(Bytes{1}),Bytes{2});
    }
}
TEST(RuntimeReplaySpool,BoundedScanPagesKeepExactCoverageAndReturnNoInterruptedPrefix) {
    RuntimeReplaySpool spool({},true);auto* db=RuntimeReplaySpoolTestAccess::Handle(spool);
    EXPECT_THROW(spool.NextBatch('m',Bytes{'m'}),std::runtime_error);
    {
        RuntimeReplaySpool::Batch batch(spool);
        for(unsigned i=0;i<600;++i)spool.Insert(Bytes{'m',uint8_t(i>>8),uint8_t(i)},Bytes{uint8_t(i)});
        spool.Insert(Bytes{'n',0},Bytes{1});batch.Commit();
    }
    spool.Freeze();Bytes after{'m'};unsigned count=0,pages=0;
    for(;;) {
        const auto rows=spool.NextBatch('m',after);if(rows.empty())break;
        EXPECT_LE(rows.size(),256u);++pages;
        for(const auto& [key,value]:rows) {
            EXPECT_EQ(key,(Bytes{'m',uint8_t(count>>8),uint8_t(count)}));
            EXPECT_EQ(value,Bytes{uint8_t(count)});after=key;++count;
        }
    }
    EXPECT_EQ(count,600u);EXPECT_EQ(pages,3u);
    const auto prepared=spool.StatementsPrepared();
    EXPECT_EQ(spool.NextBatch('m',Bytes{'m'}).size(),256u);
    EXPECT_EQ(spool.StatementsPrepared(),prepared);
    sqlite3_trace_v2(db,SQLITE_TRACE_ROW,[](unsigned kind,void* context,void*,void*) {
        if(kind==SQLITE_TRACE_ROW)sqlite3_interrupt(static_cast<sqlite3*>(context));return 0;
    },db);
    EXPECT_THROW(spool.NextBatch('m',Bytes{'m'}),std::runtime_error);
    sqlite3_trace_v2(db,0,nullptr,nullptr);
    EXPECT_EQ(spool.NextBatch('m',Bytes{'m'}).size(),256u);
    EXPECT_EQ(sqlite3_get_autocommit(db),1);
}
TEST(RuntimeReplaySpool,MalformedStorageAndInterruptedReadRefuse) {
    RuntimeReplaySpool spool;sqlite3* db=RuntimeReplaySpoolTestAccess::Handle(spool);
    {RuntimeReplaySpool::Batch batch(spool);spool.Insert(Bytes{1},Bytes{0,2,0,3});batch.Commit();}
    sqlite3_trace_v2(db,SQLITE_TRACE_ROW,[](unsigned kind,void* context,void* statement,void*) {
        if(kind==SQLITE_TRACE_ROW) {
            const char* sql=sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
            if(sql&&std::string(sql)=="SELECT v,tag FROM records WHERE k=?1")sqlite3_interrupt(static_cast<sqlite3*>(context));
        }
        return 0;
    },db);
    EXPECT_THROW((void)spool.Get(Bytes{1}),std::runtime_error);sqlite3_trace_v2(db,0,nullptr,nullptr);
    EXPECT_EQ(*spool.Get(Bytes{1}),(Bytes{0,2,0,3}));
    ASSERT_EQ(sqlite3_exec(db,"UPDATE records SET v='text'",nullptr,nullptr,nullptr),SQLITE_OK);
    EXPECT_THROW((void)spool.Get(Bytes{1}),std::runtime_error);
    EXPECT_THROW((void)spool.Get(Bytes{}),std::runtime_error);
    EXPECT_THROW((void)spool.Get(Bytes(RuntimeReplaySpool::MaximumKeyBytes+1)),std::runtime_error);
}
TEST(RuntimeReplaySpool,PagerSpillsWhileRecordsRemainExact) {
    RuntimeReplaySpool spool;Bytes value(8192);for(size_t i=0;i<value.size();++i)value[i]=uint8_t(i);
    const int initial=spool.UsageNow().pager_bytes;
    for(uint64_t page=0;page<32;++page) {
        RuntimeReplaySpool::Batch batch(spool);
        for(uint64_t i=0;i<64;++i)spool.Insert(Sequence(page*64+i),value);
        batch.Commit();
    }
    spool.Freeze();const auto usage=spool.UsageNow();
    // Actual pager allocation, not an RSS/allocator-total claim. Sixteen MiB
    // of values must not become a sixteen MiB private pager cache.
    EXPECT_LT(usage.pager_bytes,2*1024*1024);EXPECT_LT(usage.pager_bytes-initial,2*1024*1024);
    EXPECT_EQ(usage.statement_bytes,0);
    for(uint64_t i:{0,63,64,1023,2047})EXPECT_EQ(*spool.Get(Sequence(i)),value);
    EXPECT_FALSE(spool.Get(Sequence(2048)));
}
TEST(RuntimeReplaySpool,FixedStatementCacheReleasesRowsAndHonorsIntegrityAndReadFailures) {
    RuntimeReplaySpool spool({},true);const Bytes key{1,1},value{2,3};
    {RuntimeReplaySpool::Batch batch(spool);spool.Insert(key,value);batch.Commit();}
    for(unsigned i=0;i<1000;++i) {
        EXPECT_EQ(spool.Get(key),value);EXPECT_FALSE(spool.Get(Bytes{1,2}));
        const auto row=spool.Next(1,Bytes{1});ASSERT_TRUE(row);EXPECT_EQ(row->second,value);
        EXPECT_FALSE(spool.Next(1,key));
    }
    const auto usage=spool.UsageNow();EXPECT_GT(usage.statement_bytes,0);EXPECT_LT(usage.statement_bytes,65536);
    auto* db=RuntimeReplaySpoolTestAccess::Handle(spool);
    sqlite3_set_authorizer(db,[](void*,int action,const char*,const char*,const char*,const char*){
        return action==SQLITE_READ?SQLITE_DENY:SQLITE_OK;
    },nullptr);
    EXPECT_THROW((void)spool.Get(key),std::runtime_error);sqlite3_set_authorizer(db,nullptr,nullptr);
    EXPECT_EQ(spool.Get(key),value);spool.Freeze();EXPECT_EQ(spool.Get(key),value);
    EXPECT_THROW((RuntimeReplaySpool::Batch(spool)),std::runtime_error);
}
TEST(RuntimeReplaySpool,DiskMembershipRetainsIndependentBranchesAndEverySplit) {
    RuntimeReplaySpool spool;Membership membership(spool);Membership::Root root=0;
    const Key zero{};std::vector<Membership::Root> snapshots;
    {RuntimeReplaySpool::Batch batch(spool);root=membership.With(root,zero);batch.Commit();}
    snapshots.push_back(root);
    for(unsigned bit=0;bit<256;++bit) {
        RuntimeReplaySpool::Batch batch(spool);root=membership.With(root,SingleBit(bit));batch.Commit();snapshots.push_back(root);
    }
    Membership::Root left=0,right=0;
    {RuntimeReplaySpool::Batch batch(spool);left=membership.With(snapshots[1],SingleBit(255));right=membership.With(snapshots[1],SingleBit(254));EXPECT_EQ(membership.With(left,SingleBit(255)),left);batch.Commit();}
    spool.Freeze();
    for(size_t i=0;i<snapshots.size();++i) {
        EXPECT_TRUE(membership.Contains(snapshots[i],zero));
        for(unsigned bit=0;bit<256;++bit)EXPECT_EQ(membership.Contains(snapshots[i],SingleBit(bit)),bit<i);
    }
    EXPECT_TRUE(membership.Contains(left,SingleBit(255)));EXPECT_FALSE(membership.Contains(left,SingleBit(254)));
    EXPECT_TRUE(membership.Contains(right,SingleBit(254)));EXPECT_FALSE(membership.Contains(right,SingleBit(255)));
    EXPECT_FALSE(membership.Contains(0,zero));
}
TEST(RuntimeReplaySpool,AlteredValuesKeysAndForeignStoreTagsRefuse) {
    RuntimeReplaySpool spool,foreign;
    {RuntimeReplaySpool::Batch batch(spool);spool.Insert(Bytes{1},Bytes{7,0,8});batch.Commit();}
    auto* original=RuntimeReplaySpoolTestAccess::Handle(spool);auto* other=RuntimeReplaySpoolTestAccess::Handle(foreign);
    auto* copy=sqlite3_backup_init(other,"main",original,"main");ASSERT_NE(copy,nullptr);
    const int copied=sqlite3_backup_step(copy,-1),finished=sqlite3_backup_finish(copy);
    ASSERT_EQ(copied,SQLITE_DONE);ASSERT_EQ(finished,SQLITE_OK);
    EXPECT_THROW((void)foreign.Get(Bytes{1}),std::runtime_error);EXPECT_EQ(*spool.Get(Bytes{1}),(Bytes{7,0,8}));
    ASSERT_EQ(sqlite3_exec(original,"UPDATE records SET k=x'02' WHERE k=x'01'",nullptr,nullptr,nullptr),SQLITE_OK);
    EXPECT_THROW((void)spool.Get(Bytes{2}),std::runtime_error);
    ASSERT_EQ(sqlite3_exec(original,"UPDATE records SET k=x'01' WHERE k=x'02'",nullptr,nullptr,nullptr),SQLITE_OK);
    EXPECT_EQ(*spool.Get(Bytes{1}),(Bytes{7,0,8}));
    ASSERT_EQ(sqlite3_exec(original,"UPDATE records SET v=x'070009'",nullptr,nullptr,nullptr),SQLITE_OK);
    EXPECT_THROW((void)spool.Get(Bytes{1}),std::runtime_error);
}
TEST(RuntimeReplaySpool,OrderedNamespaceWalkAuthenticatesEveryReturnedRow) {
    RuntimeReplaySpool spool;
    {RuntimeReplaySpool::Batch batch(spool);spool.Insert(Bytes{'g',9},Bytes{1});spool.Insert(Bytes{'h',0},Bytes{2});spool.Insert(Bytes{'h',2},Bytes{3});spool.Insert(Bytes{'i',0},Bytes{4});batch.Commit();}
    const auto first=spool.Next('h',Bytes{'h'});ASSERT_TRUE(first);EXPECT_EQ(first->first,(Bytes{'h',0}));EXPECT_EQ(first->second,Bytes{2});
    const auto second=spool.Next('h',first->first);ASSERT_TRUE(second);EXPECT_EQ(second->first,(Bytes{'h',2}));EXPECT_EQ(second->second,Bytes{3});
    EXPECT_FALSE(spool.Next('h',second->first));
    ASSERT_EQ(sqlite3_exec(RuntimeReplaySpoolTestAccess::Handle(spool),"UPDATE records SET v=x'09' WHERE k=x'6802'",nullptr,nullptr,nullptr),SQLITE_OK);
    EXPECT_THROW((void)spool.Next('h',first->first),std::runtime_error);
    EXPECT_THROW((void)spool.Next('h',Bytes{'g'}),std::runtime_error);
}
} // namespace
