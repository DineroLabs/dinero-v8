#pragma once
#ifdef DINERO_TEST_ORCHARD_ORIGIN
namespace {
class OrchardRpcMiningFixture {
public:
    RawIngressFixture raw;
    ExecutionContext execution;
    std::shared_ptr<const OrchardMiningTemplate> reference;
    OrchardRpcMiningFixture() {
        execution.daemon=&raw.context;
        reference=raw.Build();OrchardAdmissionFixture::Require(bool(reference));
    }
    din::Json Job() {
        din::Json p;p["address"]=OrchardMiningPayout;
        return ::rpc_mining_getjob(execution,p);
    }
    static BlockHeader Header(const din::Json& job) {
        std::vector<uint8_t> bytes;
        OrchardAdmissionFixture::Require(job.isMember("header_hex") && util::unhex(job["header_hex"].asString(),bytes));
        const auto header=BlockHeader::Deserialize(bytes);OrchardAdmissionFixture::Require(bool(header));
        return *header;
    }
    static uint32_t Nonce(const din::Json& job,bool meets_target=true) {
        auto header=Header(job);const auto target=uint256::FromHexUnsafe(job["target"].asString());
        for(uint32_t nonce=0;nonce<100000;++nonce) {
            header.nonce=nonce;if((!(target<header.GetHash()))==meets_target)return nonce;
        }
        throw std::runtime_error("bounded regtest nonce search exhausted");
    }
    din::Json Submit(const din::Json& job,uint32_t nonce) {
        din::Json p;p["job_id"]=job["job_id"];p["nonce"]=nonce;
        return ::rpc_mining_submit(execution,p);
    }
};
}
// What a miner is told about its block. A block the node kept but did not
// make the tip is "block-retained", never "block-rejected": the work was not
// refused. Runs without a node, so it holds on every machine.
TEST(OrchardMiningRpc, AKeptBlockIsAnsweredAsRetainedNotRejected) {
    uint256 hash;hash.data[0]=7;uint256 other;other.data[0]=8;
    const auto answer=[&](BlockAcceptResult accepted,bool orchard_job){
        return ::MiningSubmitRefusal(accepted,orchard_job,hash,104);};
    for(const bool orchard_job:{true,false}) {
        const auto kept=answer({BlockRejectCode::STORED_NOT_VALIDATED,"retained",hash,104,false,false},orchard_job);
        ASSERT_TRUE(kept.isObject());
        EXPECT_EQ(kept["code"].asString(),"block-retained");
        EXPECT_NE(kept["error"].asString().find("kept"),std::string::npos)<<kept.toStyledString();
        EXPECT_EQ(kept["error"].asString().find("connected if"),std::string::npos);   // promises nothing about later
        const auto refused=answer(BlockAcceptResult::Rejected(BlockRejectCode::CONNECT_FAILED,"connect failed",hash,104),orchard_job);
        EXPECT_EQ(refused["code"].asString(),"block-rejected");EXPECT_EQ(refused["error"].asString(),"connect failed");
        const auto invalid=answer(BlockAcceptResult::Rejected(BlockRejectCode::INVALID_TRANSACTION,"invalid",hash,104),orchard_job);
        EXPECT_EQ(invalid["code"].asString(),"block-rejected");
        EXPECT_TRUE(answer({BlockRejectCode::OK,"connected",hash,104,true,false},orchard_job).isNull());
    }
    // An Orchard job counts only when this very block was connected at this height.
    EXPECT_EQ(answer({BlockRejectCode::OK,"ok",hash,104,false,false},true)["code"].asString(),"block-rejected");
    EXPECT_EQ(answer({BlockRejectCode::OK,"ok",other,104,true,false},true)["code"].asString(),"block-rejected");
    EXPECT_EQ(answer({BlockRejectCode::OK,"ok",hash,105,true,false},true)["code"].asString(),"block-rejected");
    EXPECT_TRUE(answer({BlockRejectCode::OK,"ok",other,105,false,false},false).isNull());
}
namespace {
// Accepts any height and a rewind, as the daemon's own owner does.
struct GeneratedBlockNotices final:RuntimeBlockNotifications {
    unsigned published=0;
    struct Block final:PreparedRuntimeBlockNotifications {
        GeneratedBlockNotices& owner;explicit Block(GeneratedBlockNotices& value):owner(value){}
        void PublishAfterCommit()noexcept override{++owner.published;}
    };
    struct Reorg final:PreparedRuntimeReorgNotifications {void Finish(RuntimeReorgProgress)noexcept override{}};
    std::unique_ptr<PreparedRuntimeBlockNotifications> Prepare(
        const RuntimeBlockBody&,uint32_t,RuntimeBlockDirection)override {return std::make_unique<Block>(*this);}
    std::unique_ptr<PreparedRuntimeReorgNotifications> PrepareReorg(
        std::shared_ptr<const RuntimeReorgPlan>)override {return std::make_unique<Reorg>();}
};
}
TEST(OrchardMiningRpc, GenerateToAddressMinesAcrossOrchardActivation) {
    OrchardRpcMiningFixture f;
    const auto notices=std::make_shared<GeneratedBlockNotices>();
    f.raw.f.service->setRuntimeBlockNotifications(notices);
    din::Json params=din::arr();params.append(2);params.append(OrchardMiningPayout);
    const auto result=::dinero::rpc::handle_generatetoaddress(nullptr,&f.raw.f.db,
        ::dinero::rpc::MiningExtrasConfig{true,false,"",0},params);
    ASSERT_FALSE(result.isMember("error"))<<result.toStyledString();
    ASSERT_EQ(result["blocks"].size(),2u);EXPECT_EQ(notices->published,2u);
    EXPECT_EQ(f.raw.f.service->GetActiveTip()->height,103u);
    std::vector<std::vector<uint8_t>> scripts;
    for(Json::ArrayIndex i=0;i<2;++i) {
        const auto stored=ReadRuntimeBlockUnderLock(f.raw.f.db,f.raw.files.get(),
            uint256::FromHexUnsafe(result["blocks"][i].asString()),102+i);
        ASSERT_TRUE(stored.ok());ASSERT_TRUE(stored->IsOrchardProfile());
        // The pending shield is mined in the first block, not left behind.
        EXPECT_EQ(stored->Orchard().Transactions().size(),i==0?2u:1u);
        scripts.push_back(stored->Orchard().Transactions().front().Historical().vin.front().scriptSig);
        // Height push, then the 24-byte session and counter push (#458).
        ASSERT_EQ(scripts.back().size(),27u);EXPECT_EQ(scripts.back()[2],24u);
    }
    EXPECT_TRUE(std::equal(scripts[0].begin()+3,scripts[0].begin()+19,scripts[1].begin()+3));
    EXPECT_FALSE(std::equal(scripts[0].begin()+19,scripts[0].end(),scripts[1].begin()+19));
}
TEST(OrchardMiningRpc, GenerateToAddressReplacesAnInvalidatedOrchardBlock) {
    OrchardRpcMiningFixture f;
    f.raw.f.service->setRuntimeBlockNotifications(std::make_shared<GeneratedBlockNotices>());
    din::Json params=din::arr();params.append(1);params.append(OrchardMiningPayout);
    const auto mine=[&] {
        const auto result=::dinero::rpc::handle_generatetoaddress(nullptr,&f.raw.f.db,
            ::dinero::rpc::MiningExtrasConfig{true,false,"",0},params);
        OrchardAdmissionFixture::Require(!result.isMember("error") && result["blocks"].size()==1);
        return uint256::FromHexUnsafe(result["blocks"][0].asString());
    };
    const auto script=[&](const uint256& hash) {
        const auto stored=ReadRuntimeBlockUnderLock(f.raw.f.db,f.raw.files.get(),hash,102);
        OrchardAdmissionFixture::Require(stored.ok() && stored->IsOrchardProfile());
        return stored->Orchard().Transactions().front().Historical().vin.front().scriptSig;
    };
    const auto first=mine();std::string error;
    ASSERT_TRUE(f.raw.f.service->InvalidateBlock(first,error))<<error;
    ASSERT_EQ(f.raw.f.service->GetActiveTip()->hash,f.raw.parent->hash);
    // An identical block would still carry the invalid mark and never connect.
    const auto second=mine();
    EXPECT_NE(first,second);EXPECT_NE(script(first),script(second));
    EXPECT_EQ(f.raw.f.service->GetActiveTip()->hash,second);
}
TEST(OrchardMiningRpc, OrdinaryJobCoinbaseCarriesOnlyTheHeight) {
    OrchardRpcMiningFixture f;const auto job=f.Job();ASSERT_FALSE(job.isMember("error"));
    auto header=f.Header(job);header.nonce=f.Nonce(job);
    ASSERT_TRUE(f.Submit(job,header.nonce).isNull());
    const auto stored=ReadRuntimeBlockUnderLock(f.raw.f.db,f.raw.files.get(),header.GetHash(),102);
    ASSERT_TRUE(stored.ok());
    EXPECT_EQ(stored->Orchard().Transactions().front().Historical().vin.front().scriptSig,
        (std::vector<uint8_t>{1,102}));
}
TEST(OrchardMiningRpc, LegacyGbtRefusesAtBoundaryAndCapablePoolGetsTypedContract) {
    OrchardRpcMiningFixture f;din::Json p;p["address"]=OrchardMiningPayout;
    const auto legacy=::rpc_getblocktemplate_v14(f.execution,p);
    EXPECT_TRUE(legacy.isMember("error"));EXPECT_FALSE(legacy.isMember("coinbasetxn"));
    p["capabilities"][0]="orchard-immutable-jobs-v1";
    const auto capable=::rpc_getblocktemplate_v14(f.execution,p);
    ASSERT_FALSE(capable.isMember("error"));EXPECT_EQ(capable["height"].asInt(),102);
    EXPECT_EQ(capable["profile"].asString(),"orchard-v1");
    EXPECT_EQ(capable["immutable_job_rpc"].asString(),"mining.getjob");
    EXPECT_FALSE(capable.isMember("coinbasetxn"));f.raw.f.CheckUnpublished();
}
TEST(OrchardMiningRpc, ActualGetJobAndSolvedSubmitRetainTypedBody) {
    OrchardRpcMiningFixture f;const auto job=f.Job();ASSERT_FALSE(job.isMember("error"))<<job["error"].asString();
    EXPECT_EQ(job["height"].asInt(),102);EXPECT_EQ(job["prev_hash"].asString(),f.raw.parent->hash.GetHex());
    auto header=f.Header(job);header.nonce=f.Nonce(job);
    const auto accepted=f.Submit(job,header.nonce);ASSERT_TRUE(accepted.isNull());
    const auto hash=header.GetHash();ASSERT_EQ(f.raw.f.service->GetActiveTip()->hash,hash);
    const auto stored=ReadRuntimeBlockUnderLock(f.raw.f.db,f.raw.files.get(),hash,102);
    ASSERT_TRUE(stored.ok());ASSERT_TRUE(stored->IsOrchardProfile());
    EXPECT_EQ(stored->Orchard().Header().SerializeForHash(),header.SerializeForHash());
    ASSERT_EQ(stored->Orchard().Transactions().size(),f.reference->Transactions().size());
    for(size_t i=1;i<stored->Orchard().Transactions().size();++i)
        EXPECT_EQ(stored->Orchard().Transactions()[i].Serialize(TxSerializationMode::WithWitness),
            f.reference->Transactions()[i].Serialize(TxSerializationMode::WithWitness));
    EXPECT_EQ(stored->Orchard().WireBytes().size(),f.reference->WireBytes().size());
    EXPECT_EQ(std::vector<uint8_t>(stored->Orchard().WireBytes().begin()+128,stored->Orchard().WireBytes().end()),
        std::vector<uint8_t>(f.reference->WireBytes().begin()+128,f.reference->WireBytes().end()));
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.raw.f.service));
    EXPECT_EQ(f.raw.notices->published,1u);
    EXPECT_EQ(f.Submit(job,header.nonce)["code"].asString(),"stale-job");
}
TEST(OrchardMiningRpc, SharedPayoutJobConnectsExactRequestedOutputs) {
    OrchardRpcMiningFixture f;
    uint64_t reward=0;
    for(const auto& output:f.reference->Transactions().front().Historical().vout)
        reward+=output.value.GetUna();
    ASSERT_GT(reward,4u);
    const std::array<std::string,2> scripts{
        "5120"+std::string(64,'1'),"5120"+std::string(64,'2')};
    din::Json parameters;parameters["address"]=OrchardMiningPayout;
    parameters["coinbase_extranonce"]=uint32_t{37};
    parameters["coinbase_outputs"][0]["script_pubkey_hex"]=scripts[0];
    parameters["coinbase_outputs"][0]["value_una"]=reward/4;
    parameters["coinbase_outputs"][1]["script_pubkey_hex"]=scripts[1];
    parameters["coinbase_outputs"][1]["value_una"]=reward-reward/4;
    const auto job=::rpc_mining_getjob(f.execution,parameters);
    ASSERT_FALSE(job.isMember("error"))<<job["error"].asString();
    auto header=f.Header(job);header.nonce=f.Nonce(job);
    ASSERT_TRUE(f.Submit(job,header.nonce).isNull());
    const auto stored=ReadRuntimeBlockUnderLock(f.raw.f.db,f.raw.files.get(),header.GetHash(),102);
    ASSERT_TRUE(stored.ok());ASSERT_TRUE(stored->IsOrchardProfile());
    const auto& coinbase=stored->Orchard().Transactions().front().Historical();
    for(size_t i=0;i<scripts.size();++i) {
        std::vector<uint8_t> script;ASSERT_TRUE(util::unhex(scripts[i],script));
        const uint64_t value=i==0?reward/4:reward-reward/4;
        EXPECT_EQ(std::count_if(coinbase.vout.begin(),coinbase.vout.end(),[&](const auto& output){
            return output.value.GetUna()==value && output.scriptPubKey==script;
        }),1);
    }
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.raw.f.service));
}
TEST(OrchardMiningRpc, InvalidSharedPayoutSumIsRefusedWithoutPublishing) {
    OrchardRpcMiningFixture f;din::Json p;p["address"]=OrchardMiningPayout;
    p["coinbase_outputs"][0]["script_pubkey_hex"]="5120"+std::string(64,'1');
    p["coinbase_outputs"][0]["value_una"]=uint64_t{2100000000000001};
    const auto refused=::rpc_mining_getjob(f.execution,p);
    EXPECT_TRUE(refused.isMember("error"));
    f.raw.f.CheckUnpublished();EXPECT_EQ(f.raw.notices->published,0u);
}
TEST(OrchardMiningRpc, DerivedPayoutJobsRetainBaseAndUniqueChannelCoinbase) {
    OrchardRpcMiningFixture f;const auto base=f.Job();ASSERT_FALSE(base.isMember("error"));
    ASSERT_EQ(base["profile"].asString(),"orchard-v1");
    din::Json p;p["address"]=OrchardMiningPayout;p["base_job_id"]=base["job_id"];
    p["coinbase_extranonce"]=uint32_t{11};p["include_block"]=true;
    const auto one=::rpc_mining_getjob(f.execution,p);ASSERT_FALSE(one.isMember("error"));
    p["coinbase_extranonce"]=uint32_t{12};
    const auto two=::rpc_mining_getjob(f.execution,p);ASSERT_FALSE(two.isMember("error"));
    EXPECT_EQ(one["height"],base["height"]);EXPECT_EQ(two["prev_hash"],base["prev_hash"]);
    EXPECT_EQ(one["transaction_count"],base["transaction_count"]);
    EXPECT_EQ(two["total_fees_una"],base["total_fees_una"]);
    EXPECT_EQ(one["coinbase_value_una"],base["coinbase_value_una"]);
    EXPECT_NE(one["header_hex"],two["header_hex"]);EXPECT_NE(one["coinbase_hex"],two["coinbase_hex"]);
    EXPECT_EQ(one["block_hex"].asString().substr(0,256),one["header_hex"].asString());
    for(uint32_t channel=13;channel<52;++channel) {
        p["coinbase_extranonce"]=channel;
        const auto derived=::rpc_mining_getjob(f.execution,p);
        ASSERT_FALSE(derived.isMember("error"))<<channel;
    }
    EXPECT_TRUE(f.Submit(base,f.Nonce(base)).isNull());
    EXPECT_EQ(f.Submit(one,f.Nonce(one))["code"].asString(),"stale-job");
    EXPECT_EQ(f.Submit(two,f.Nonce(two))["code"].asString(),"stale-job");
}
TEST(OrchardMiningRpc, ExportedTypedFrameSurvivesCacheEvictionAndBoundedTimeRolling) {
    OrchardRpcMiningFixture f;din::Json p;p["address"]=OrchardMiningPayout;p["include_block"]=true;
    const auto retained=::rpc_mining_getjob(f.execution,p);ASSERT_FALSE(retained.isMember("error"));
    ASSERT_GT(retained["transaction_count"].asUInt64(),1u); // real Orchard shield body
    ASSERT_EQ(retained["coinbase_merkle_path"].size(),1u);
    for(unsigned i=0;i<40;++i)ASSERT_FALSE(f.Job().isMember("error"));
    EXPECT_EQ(f.Submit(retained,f.Nonce(retained))["code"].asString(),"stale-job");
    auto header=f.Header(retained);++header.timestamp;
    const auto target=uint256::FromHexUnsafe(retained["target"].asString());
    for(header.nonce=0;header.nonce<100000 && target<header.GetHash();++header.nonce){}
    ASSERT_FALSE(target<header.GetHash());
    std::vector<uint8_t> wire;ASSERT_TRUE(util::unhex(retained["block_hex"].asString(),wire));
    const auto prefix=header.SerializeForHash();std::copy(prefix.begin(),prefix.end(),wire.begin());
    const auto accepted=f.raw.Submit(wire);ASSERT_TRUE(accepted.accepted())<<accepted.reason;
    EXPECT_EQ(f.raw.f.service->GetActiveTip()->hash,header.GetHash());
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.raw.f.service));
}
TEST(OrchardMiningRpc, InvalidPoolPayoutShapesCannotPublishOrConsumeBase) {
    OrchardRpcMiningFixture f;const auto base=f.Job();ASSERT_FALSE(base.isMember("error"));
    din::Json p;p["address"]=OrchardMiningPayout;p["base_job_id"]=base["job_id"];
    p["coinbase_outputs"][0]["script_pubkey_hex"]="5120"+std::string(64,'1');
    p["coinbase_outputs"][0]["value_una"]=base["coinbase_value_una"];
    const auto good=p;
    for (const auto& value:std::vector<din::Json>{din::Json(-1),din::Json(0.25),din::Json("100")}) {
        p=good;p["coinbase_outputs"][0]["value_una"]=value;
        EXPECT_TRUE(::rpc_mining_getjob(f.execution,p).isMember("error"));
    }
    for(const auto& script:std::vector<std::string>{"","xyz","6a","0",std::string(20002,'1')}) {
        p=good;p["coinbase_outputs"][0]["script_pubkey_hex"]=script;
        EXPECT_TRUE(::rpc_mining_getjob(f.execution,p).isMember("error"));
    }
    p=good;p["base_job_id"]="expired-or-foreign";
    EXPECT_TRUE(::rpc_mining_getjob(f.execution,p).isMember("error"));
    p=good;p["coinbase_extranonce"]=uint64_t{0x100000000};
    EXPECT_TRUE(::rpc_mining_getjob(f.execution,p).isMember("error"));
    f.raw.f.CheckUnpublished();EXPECT_EQ(f.raw.notices->published,0u);
    EXPECT_TRUE(f.Submit(base,f.Nonce(base)).isNull());
}
TEST(OrchardMiningRpc, MissingProviderAndWrongOwnerRefuseThenRetry) {
    OrchardRpcMiningFixture f;f.raw.f.service->setRuntimeBlockNotifications(nullptr);
    EXPECT_TRUE(f.Job().isMember("error"));f.raw.f.CheckUnpublished();
    f.raw.f.service->setRuntimeBlockNotifications(f.raw.notices);
    const auto job=f.Job();ASSERT_FALSE(job.isMember("error"))<<job["error"].asString();const auto nonce=f.Nonce(job);
    DaemonContext unrelated;DaemonContext::setInstance(&unrelated);
    const auto refused=f.Submit(job,nonce);DaemonContext::setInstance(&f.raw.context);
    EXPECT_EQ(refused["code"].asString(),"stale-job");
    f.raw.f.CheckUnpublished();EXPECT_EQ(f.raw.notices->published,0u);
    EXPECT_TRUE(f.Submit(job,nonce).isNull());EXPECT_EQ(f.raw.notices->published,1u);
}
TEST(OrchardMiningRpc, InvalidTimeAndHighHashPreserveStoredJob) {
    OrchardRpcMiningFixture f;const auto job=f.Job();ASSERT_FALSE(job.isMember("error"))<<job["error"].asString();
    const auto nonce=f.Nonce(job);din::Json p;p["job_id"]=job["job_id"];p["nonce"]=nonce;
    p["ntime"]=job["min_time"].asInt64()-1;
    EXPECT_EQ(::rpc_mining_submit(f.execution,p)["code"].asString(),"invalid-ntime");
    p["ntime"]=job["max_time"].asInt64()+1;
    EXPECT_EQ(::rpc_mining_submit(f.execution,p)["code"].asString(),"invalid-ntime");
    EXPECT_EQ(f.Submit(job,f.Nonce(job,false))["code"].asString(),"high-hash");
    EXPECT_EQ(f.raw.notices->published,0u);f.raw.f.CheckUnpublished();
    EXPECT_TRUE(f.Submit(job,nonce).isNull());EXPECT_EQ(f.raw.notices->published,1u);
}
TEST(OrchardMiningRpc, CanonicalParentChangeRejectsOldJob) {
    OrchardRpcMiningFixture f;const auto job=f.Job();ASSERT_FALSE(job.isMember("error"))<<job["error"].asString();
    const auto nonce=f.Nonce(job);auto competitor=f.Header(job);competitor.nonce=nonce+1;
    const auto target=uint256::FromHexUnsafe(job["target"].asString());
    while(target<competitor.GetHash() && competitor.nonce<100000)++competitor.nonce;
    ASSERT_FALSE(target<competitor.GetHash());
    auto bytes=f.reference->WireBytes();const auto prefix=competitor.SerializeForHash();std::copy(prefix.begin(),prefix.end(),bytes.begin());
    const auto connected=f.raw.Submit(bytes);ASSERT_TRUE(connected.accepted())<<connected.reason;
    EXPECT_EQ(f.Submit(job,nonce)["code"].asString(),"stale-job");
    EXPECT_EQ(f.raw.f.service->GetActiveTip()->hash,competitor.GetHash());EXPECT_EQ(f.raw.notices->published,1u);
    EXPECT_TRUE(ShieldedStateStartupTestAccess::AuditBoundary(*f.raw.f.service));
}
// Owner's Mac, 2026-11-24, GPU mining 25-35 blocks a minute: mining.getjob
// answered "Selected Orchard mining construction unavailable" twice, and the
// node log said "mining/before-image (Corruption)". Nothing was corrupt: a
// block had arrived while the job was being built. The job is now built once
// more on the new tip; other failures are reported as before.
TEST(OrchardMiningRpc, AJobWhoseTipMovedWhileItWasBuiltIsBuiltOnceMore) {
    using dinero::rpc::BuildOrchardJobOnceMoreIfTipMoved;
    int builds=0;bool rebuilt=true;
    // Built first time: one build, no second look at the tip.
    EXPECT_EQ(BuildOrchardJobOnceMoreIfTipMoved([&]{++builds;return 7;},
        []()->std::optional<int>{ADD_FAILURE()<<"tip read after a successful build";return 1;},1,&rebuilt),7);
    EXPECT_EQ(builds,1);EXPECT_FALSE(rebuilt);
    // The tip moved during a failed build: built again, and that job is returned.
    builds=0;
    EXPECT_EQ(BuildOrchardJobOnceMoreIfTipMoved([&]{if(++builds==1)throw std::runtime_error("stale");return 9;},
        []()->std::optional<int>{return 2;},1,&rebuilt),9);
    EXPECT_EQ(builds,2);EXPECT_TRUE(rebuilt);
    // The tip did not move: the failure is the caller's, with one build only.
    builds=0;
    EXPECT_THROW(BuildOrchardJobOnceMoreIfTipMoved([&]()->int{++builds;throw std::runtime_error("real");},
        []()->std::optional<int>{return 1;},1,&rebuilt),std::runtime_error);
    EXPECT_EQ(builds,1);EXPECT_FALSE(rebuilt);
    // The tip cannot be read: no second build.
    builds=0;
    EXPECT_THROW(BuildOrchardJobOnceMoreIfTipMoved([&]()->int{++builds;throw std::runtime_error("real");},
        []()->std::optional<int>{return std::nullopt;},1,&rebuilt),std::runtime_error);
    EXPECT_EQ(builds,1);
    // It moved, and the second build fails too: reported, never a third build.
    builds=0;
    EXPECT_THROW(BuildOrchardJobOnceMoreIfTipMoved([&]()->int{++builds;throw std::runtime_error("again");},
        []()->std::optional<int>{return 2;},1,&rebuilt),std::runtime_error);
    EXPECT_EQ(builds,2);
}
#else
TEST(OrchardMiningRpc, MissingServiceRefusesWithoutBackend) {
    ExecutionContext context;din::Json p;p["address"]="unused-isolated-address";
    EXPECT_EQ(::rpc_mining_getjob(context,p)["error"].asString(),"DaemonContext not available");
}
#endif
