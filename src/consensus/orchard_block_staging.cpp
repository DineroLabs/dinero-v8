#include "consensus/orchard_block_staging.h"
#include "consensus/orchard_selected_consistency.h"
#include "consensus/orchard_catalog_validation.h"
#include "consensus/orchard_catalog_transition.h"
#include "consensus/orchard_catalog_coin_view.h"
#include "consensus/orchard_canonical_stump_transition.h"
#include "consensus/utreexo_canonical_roots_activation.h"
#include <type_traits>
#include "storage/chain_db.h"
#include "storage/orchard_snapshot_base.h"
#include "storage/block_storage.h"
#include "consensus/block_index.h"
#include "consensus/orchard_block_filter.h"
#include "consensus/filter_commitment.h"
#include "consensus/orchard_state_root.h"
#include "consensus/orchard_profile.h"
#include "consensus/orchard_legacy_accounting.h"
#include "consensus/chainparams.h"
#include "consensus/merkle_root.h"
#include "storage/archival_block_reader.h"
#include "consensus/state_commitment.h"
#include "consensus/shielded/shielded_root.h"
#include <set>
#include <exception>
#include <map>
#include "consensus/undo.h"
#include "consensus/utreexo_delta_codec.h"
#include "consensus/utreexo_maturity_leaf_activation.h"
#include "util/hex.h"
#include "crypto/sha256.h"
#include <cstdio>

namespace dinero {
Status ChainDB::stageOrchardBlock(const ChainWriteToken& token,const OrchardBlockCandidate& block,
    bool require_witness_commitment,rocksdb::WriteBatch& batch) {
    (void)token;
    if(!db_)return Status::Internal;
    std::string error;
    if(!block.Header().IsReservedValid() || !block.CheckSizeLimits(error) ||
        !block.CheckIdentityCommitments(require_witness_commitment,error))return Status::Invalid;
    const auto& bytes=block.WireBytes();
    return convertRocksDBStatus(batch.Put(cf_[idx_blocks_].get(),makeBlockKey(block.Header().GetHash()),
        rocksdb::Slice(reinterpret_cast<const char*>(bytes.data()),bytes.size())));
}
}

namespace dinero::consensus {
namespace {
class DatabaseCoins final : public ChainStateView {
public:
    DatabaseCoins(const ChainDB& db, uint32_t height) : db_(db), height_(height) {}
    StatusOr<UTXOEntry> getCoin(const OutPoint& point) const override {
        const auto result = db_.getCoin(point.txid.AsUint256(), point.vout);
        if (!result.ok()) return result.status();
        const auto& coin = *result;
        if (coin.height < 0 || uint32_t(coin.height) > height_ || coin.amount > orchard::kMaxMoneyUna)
            return Status::Corruption;
        // ChainDB Coin uses hex text, as written by BlockAcceptor and the
        // persistent UTXO adapter. Never reinterpret that text as script bytes.
        // Validate ASCII first: util::unhex's case folding takes a char.
        if (!std::all_of(coin.script_pubkey.begin(),coin.script_pubkey.end(),[](unsigned char c) {
            return (c>='0'&&c<='9') || (c>='a'&&c<='f') || (c>='A'&&c<='F');
        })) return Status::Corruption;
        std::vector<uint8_t> script;
        if (!util::unhex(coin.script_pubkey,script)) return Status::Corruption;
        return UTXOEntry(AmountUna::Una(coin.amount),script, uint32_t(coin.height),
            coin.coinbase, coin.is_confidential, coin.commitment);
    }
    bool hasCoin(const OutPoint& point) const override {
        const auto coin = getCoin(point);
        if (!coin.ok() && coin.status() != Status::NotFound) throw OrchardCoinLookupError(coin.status());
        return coin.ok();
    }
    uint32_t getHeight() const override { return height_; }
private:
    const ChainDB& db_;
    const uint32_t height_;
};
Coin StoredCoin(const UTXOEntry& coin) {
    Coin result; result.amount=coin.value.GetUna();
    result.script_pubkey=util::hex(coin.scriptPubKey);
    result.height=static_cast<int>(coin.height);result.coinbase=coin.isCoinbase;
    result.is_confidential=coin.is_confidential;result.commitment=coin.commitment;
    return result;
}
void StorageCheck(Status status) { if (status != Status::Ok) throw OrchardStateLookupError(status); }
class EmptyBatchGuard {
public:
    explicit EmptyBatchGuard(rocksdb::WriteBatch& batch) : batch_(batch), exceptions_(std::uncaught_exceptions()) {
        if (batch.Count()!=0) throw OrchardStateLookupError(Status::Invalid);
        batch_.SetSavePoint();
    }
    ~EmptyBatchGuard() {
        // Return-value construction may allocate. Release the savepoint only
        // after that succeeds; unwinding must still roll back the entire batch.
        const auto status=kept_ && std::uncaught_exceptions()==exceptions_
            ? batch_.PopSavePoint() : batch_.RollbackToSavePoint();
        if (!status.ok()) std::terminate();
    }
    void Keep() noexcept { kept_=true; }
private:
    rocksdb::WriteBatch& batch_;int exceptions_;bool kept_=false;
};
template<class T> T RequiredLocal(StatusOr<T> result) {
    if(!result.ok())throw OrchardStateLookupError(result.status()==Status::NotFound?Status::Corruption:result.status());
    return std::move(result.value());
}
arith_uint256 StoredHeaderWork(const ChainDB& db,const BlockHeader& header,uint32_t height) {
    const auto hash=header.GetHash();
    const auto stored=RequiredLocal(db.getHeader(hash));
    if(height>INT32_MAX || RequiredLocal(db.getBlockHeight(hash))!=int(height) ||
        stored.SerializeForHash()!=header.SerializeForHash())throw OrchardStateLookupError(Status::Corruption);
    return RequiredLocal(db.getBlockWork(hash));
}
void CheckStateMarkers(const ChainDB& db,uint32_t height,const uint256& hash,const uint256& root,
    const OrchardSelectedConsistency* selected=nullptr) {
    const auto tip=RequiredLocal(db.getTip());
    const auto validated=RequiredLocal(db.getValidatedTip());
    const auto marker=RequiredLocal(db.getForestTipMarker());
    if(selected)selected->Check(db);
    else if(storage::ReadOrchardActivationOrigin(db)||validated.height!=int(height)||validated.hash!=hash)
        throw OrchardStateLookupError(Status::Corruption,"selected-origin/requires-owner");
    if(height>INT32_MAX || tip.height!=int(height) || tip.hash!=hash ||
        marker.height!=int(height) || marker.block_hash!=hash || marker.forest_root!=root ||
        RequiredLocal(db.getBlockHashByHeight(int(height)))!=hash)
        throw OrchardStateLookupError(Status::Corruption);
}
void StageMarkers(ChainDB& db,const ChainWriteToken& token,const BlockHeader& header,
    uint32_t height,const arith_uint256& work,rocksdb::WriteBatch& batch,
    const OrchardSelectedConsistency* selected=nullptr) {
    const auto hash=header.GetHash();
    StorageCheck(db.putForestTipMarker(token,{int32_t(height),hash,header.utreexo_root},&batch));
    StorageCheck(db.putHeightIndex(token,int(height),hash,&batch));
    StorageCheck(db.setTip(token,hash,int(height),work,&batch));
    if(selected)selected->Check(db); // Retain the original independent-history anchor.
    else StorageCheck(db.setValidatedTip(token,hash,int(height),&batch));
}
std::string CommitKey(uint32_t height,const uint256& hash) {
    char height_hex[9];std::snprintf(height_hex,sizeof(height_hex),"%08x",height);
    // Versioned separately from the legacy shielded journal, whose fingerprint
    // covers different containers. A retained row is NOT an active-tip pointer.
    return std::string("orchard_consensus_journal:v1:")+height_hex+":"+hash.GetHex();
}
template<class Accumulator>
std::string CommitRecord(const OrchardBlockContext& context,const BlockHeader& header,
    const arith_uint256& work,const Accumulator& forest,const storage::OrchardStoredState& state) {
    (void)orchard::SigningContext::Create(context.domain,0,{}, {},0);
    const auto root=forest.getCommitment();
    if(context.activation_height==UINT32_MAX || !context.activation_height ||
        state.height<context.activation_height || state.height!=context.height ||
        state.block_hash!=context.block_hash || header.GetHash()!=context.block_hash ||
        header.prev_block_hash!=context.parent_hash ||
        !std::equal(root.begin(),root.end(),header.utreexo_root.begin()))
        throw OrchardStateLookupError(Status::Corruption);
    const auto frontier=[&] {
        try{return orchard::OrchardFrontier::Decode({
            reinterpret_cast<const uint8_t*>(state.frontier.data()),state.frontier.size()});}
        catch(const orchard::BackendError& e){throw OrchardStateLookupError(
            e.Status()==DINERO_ORCHARD_PANIC?Status::Internal:Status::Corruption);}
    }();
    if(frontier.Size()!=state.tree_size || state.pool_balance>orchard::kMaxMoneyUna ||
        !std::equal(frontier.Root().begin(),frontier.Root().end(),state.anchor.begin()))
        throw OrchardStateLookupError(Status::Corruption);
    crypto::CSHA256 hash;hash.Write("DIN/orchard/chainstate-commit/v1");
    const auto number=[&](uint64_t value,size_t width) {
        std::array<uint8_t,8> bytes{};for(size_t i=0;i<width;++i)bytes[i]=uint8_t(value>>(8*i));
        hash.Write(bytes.data(),width);
    };
    number(context.domain.network_code,1);hash.Write(context.domain.genesis_wire.data(),32);
    number(context.domain.branch_id,4);number(context.activation_height,4);number(context.height,4);
    const auto bytes=header.SerializeForHash();hash.Write(bytes.data(),bytes.size());
    hash.Write(work.GetHex());number(forest.getNumLeaves(),8);
    number(state.pool_balance,8);number(state.tree_size,8);hash.Write(state.anchor.begin(),32);
    number(state.frontier.size(),4);hash.Write(state.frontier);
    const auto digest=hash.Finalize();
    return std::string("DOC1")+std::string(digest.begin(),digest.end());
}
template<class Accumulator>
void CheckCommitRecord(const ChainDB& db,const OrchardBlockContext& context,const BlockHeader& header,
    const arith_uint256& work,const Accumulator& forest,const storage::OrchardStoredState& state) {
    std::string stored;const auto status=db.getRaw(CommitKey(context.height,context.block_hash),stored);
    if(status!=Status::Ok)throw OrchardStateLookupError(status==Status::NotFound?Status::Corruption:status);
    if(stored!=CommitRecord(context,header,work,forest,state))throw OrchardStateLookupError(Status::Corruption);
}
void FillFrozenLegacy(const ChainDB& db,storage::LegacyRetirementRecord& r,
    uint32_t selected_height,const uint256& selected_hash) {
    const auto bad=[] { throw OrchardStateLookupError(Status::Corruption); };
    const auto marker=RequiredLocal(db.getShieldedTipMarker());
    if (marker.height!=int32_t(selected_height) || marker.block_hash!=selected_hash) bad();
    const auto frontier=RequiredLocal(db.getShieldedState(ChainDB::ShieldedStateRecord::Frontier));
    const auto anchors=RequiredLocal(db.getShieldedState(ChainDB::ShieldedStateRecord::AnchorHistory));
    shielded::CommitmentTree tree;shielded::AnchorHistory history;
    if (!tree.DeserializeFrontier(reinterpret_cast<const uint8_t*>(frontier.data()),frontier.size()) ||
        history.DeserializePersistenceBytes({anchors.begin(),anchors.end()})!=shielded::AnchorHistory::IoResult::Ok ||
        tree.Size()!=marker.tree_size) bad();
    const auto root=tree.Root();
    if (!std::equal(root.begin(),root.end(),marker.shielded_root.begin())) bad();
    std::vector<shielded::NullifierEntry> entries;std::set<shielded::Hash> unique;
    bool valid=true;
    StorageCheck(db.forEachShieldedNullifier([&](uint32_t height,const uint8_t* bytes) {
        shielded::NullifierEntry entry;entry.height=height;std::copy(bytes,bytes+32,entry.nullifier.begin());
        if (height<r.legacy_epoch_height || height>=r.activation_height ||
            entries.size()>=marker.nullifier_count || !unique.insert(entry.nullifier).second) {
            valid=false;return false;
        }
        entries.push_back(entry);return true;
    }));
    if (!valid || entries.size()!=marker.nullifier_count) bad();
    const auto composite=shielded::ComputeShieldedRootFromParts({root.begin(),root.end()},tree.Size(),
        shielded::ComputeNullifierAccumulator(std::move(entries)),history.SerializeBytes());
    if (!composite) bad();
    r.legacy_state_root=*composite;r.tree_root=marker.shielded_root;
    r.tree_size=tree.Size();r.nullifier_count=marker.nullifier_count;
}
void CheckFrozenLegacy(const ChainDB& db,const storage::LegacyRetirementRecord& r,
    const OrchardBlockContext& c,uint32_t selected_height,const uint256& selected_hash) {
    const auto bad=[] { throw OrchardStateLookupError(Status::Corruption); };
    if (r.network_code!=c.domain.network_code || r.branch_id!=c.domain.branch_id ||
        !std::equal(r.genesis.begin(),r.genesis.end(),c.domain.genesis_wire.begin()) ||
        r.activation_height!=c.activation_height || !r.activation_height ||
        r.legacy_epoch_height>=r.activation_height || r.boundary_parent.IsNull() ||
        r.retired_value>orchard::kMaxMoneyUna) bad();
    if(const auto base=storage::ReadOrchardSnapshotBase(db)) {
        const auto retired=RequiredLocal(db.getLegacyRetirementState());
        const auto marker=RequiredLocal(db.getShieldedTipMarker());
        if(selected_height<base->height || retired.record!=r || retired.height!=selected_height ||
            retired.block_hash!=selected_hash || base->retirement!=storage::OrchardSnapshotRetirementFingerprint(r) ||
            marker.height!=int32_t(selected_height)||marker.block_hash!=selected_hash||marker.shielded_root!=r.tree_root||
            marker.tree_size!=r.tree_size||marker.nullifier_count!=r.nullifier_count)bad();
        // Old bytes are intentionally omitted. This receipt is part of every
        // selected DNORST02 root; root checks below still run before staging.
        return;
    }
    auto derived=r;FillFrozenLegacy(db,derived,selected_height,selected_hash);
    if (derived!=r) bad();
}
uint256 StateRoot(const ChainDB& db,const OrchardBlockContext& c,const storage::LegacyRetirementRecord& r,
    const storage::OrchardStoredState& s,const storage::OrchardCommitmentSets& sets,
    const storage::catalog::State* authenticated_parent=nullptr) {
    try {
        std::optional<storage::catalog::State> stored;
        if(OrchardCatalogCommitmentActive(Params(),c.height) && !authenticated_parent) {
            stored=storage::catalog::State::Decode(RequiredLocal(db.getOrchardCatalogState(c.parent_hash)));
            authenticated_parent=&*stored;
        }
        return ComputeOrchardSelectedStateRoot({c.domain,c.activation_height,c.height,c.parent_hash},r,s,sets,
            Params().orchard_catalog_commitment_activation_height,authenticated_parent);
    }
    catch(const std::invalid_argument&){throw OrchardStateLookupError(Status::Corruption);}
    catch(const orchard::BackendError& e){throw OrchardStateLookupError(
        e.Status()==DINERO_ORCHARD_PANIC?Status::Internal:Status::Corruption);}
}
void CheckRoot(const OrchardBlockCandidate& block,const uint256& expected,bool local) {
    const auto found=FindStateCommitment(block.Transactions().at(0).Historical(),StateCommitmentEncoding::Orchard);
    if (found.status!=StateCommitmentStatus::Ok || found.root!=expected) {
        if (local) throw OrchardStateLookupError(Status::Corruption);
        throw OrchardStateError(OrchardStateErrorCode::StateCommitment);
    }
}
OrchardBlockContext ParentContext(const OrchardBlockContext& current,const BlockHeader& parent) {
    auto result=current;--result.height;result.block_hash=parent.GetHash();result.parent_hash=parent.prev_block_hash;
    return result;
}
struct UndoCoinModel {
    std::map<OutPoint,UTXOEntry> created;
    std::set<OutPoint> spent,expected_created,expected_spent;
};
UndoCoinModel CheckUndoBody(const OrchardBlockCandidate& block,uint32_t height,const UndoRecord& undo) {
    const auto corrupt=[] { throw OrchardStateLookupError(Status::Corruption); };
    if (undo.pre_block_shielded_frontier || undo.pre_block_shielded_anchors || undo.pre_reset_shielded_epoch) corrupt();
    // Reconstruct exact net row identities from the authenticated body, without
    // re-running signatures against coins that have already been spent.
    UndoCoinModel model;
    auto& created=model.created;auto& spent=model.spent;
    std::set<TxId> ids;
    for (size_t index=0;index<block.Transactions().size();++index) {
        const auto& parsed=block.Transactions()[index];const auto id=parsed.GetTxid();
        if (!ids.insert(id).second) corrupt();
        if (parsed.IsOrchard()) {
            for (const auto& input:parsed.Orchard().Inputs()) {
                uint256 hash;std::copy(input.txid_wire.begin(),input.txid_wire.end(),hash.begin());
                if (!spent.emplace(TxId(hash),input.output_index).second) corrupt();
            }
            for (size_t i=0;i<parsed.Orchard().Outputs().size();++i) {
                const auto& out=parsed.Orchard().Outputs()[i];
                created.emplace(OutPoint(id,uint32_t(i)),UTXOEntry(AmountUna::Una(out.amount_una),out.script_pub_key,height,false));
            }
        } else {
            const auto& tx=parsed.Historical();
            if (tx.IsCoinbase()!=(index==0) || Transaction::IsShieldedVersion(tx.version) || !tx.shielded_bundle_bytes.empty()) corrupt();
            if (index!=0) for (const auto& input:tx.vin)
                if (!spent.emplace(input.prevout.txid,input.prevout.vout).second) corrupt();
            for (size_t i=0;i<tx.vout.size();++i) {
                const auto& out=tx.vout[i];
                if (out.is_confidential || !out.commitment.empty() || out.value.GetUna()>orchard::kMaxMoneyUna) corrupt();
                created.emplace(OutPoint(id,uint32_t(i)),UTXOEntry(out.value,out.scriptPubKey,height,index==0));
            }
        }
    }
    auto& expected_created=model.expected_created;auto& expected_spent=model.expected_spent;
    for (const auto& [point,coin]:created) if (!spent.contains(point)) expected_created.insert(point);
    for (const auto& point:spent) if (!created.contains(point)) expected_spent.insert(point);
    std::set<OutPoint> undo_created,undo_spent;
    for (const auto& coin:undo.created) if (!undo_created.emplace(TxId(coin.txid),coin.vout).second) corrupt();
    for (const auto& coin:undo.spent) {
        if (!undo_spent.emplace(TxId(coin.prev_txid),coin.prev_vout).second ||
            coin.height>=height || coin.value>orchard::kMaxMoneyUna ||
            coin.is_confidential || !coin.commitment.empty()) corrupt();
    }
    if (undo_created!=expected_created || undo_spent!=expected_spent) corrupt();
    return model;
}
void CheckUndoDeltaCoins(const std::vector<OrchardCoinChange>& changes,
    const UtreexoDelta& delta,const UtreexoForest& restored) {
    // The undo record's shape alone cannot authenticate its restored coins.
    // Require correspondence under the existing creation-height leaf rules to the delta
    // whose rollback just reproduced the selected parent's forest commitment.
    std::set<UtreexoHash> removed,added;
    for(const auto& leaf:delta.deletedLeaves)
        if(!removed.insert(leaf.leafHash).second)throw OrchardStateLookupError(Status::Corruption);
    for(const auto& leaf:delta.addedLeaves)
        if(!added.insert(leaf.hash).second)throw OrchardStateLookupError(Status::Corruption);
    for(const auto& change:changes) {
        const auto hash=[&](const UTXOEntry& coin) {
            return HashUTXOForCreationHeight(change.outpoint.txid.AsUint256(),change.outpoint.vout,
                coin.value.GetUna(),coin.scriptPubKey,coin.height,coin.isCoinbase);
        };
        if(change.before) {
            if(added.erase(hash(*change.before))!=1)throw OrchardStateLookupError(Status::Corruption);
        }
        if(change.after) {
            const auto leaf=hash(*change.after);
            if(removed.erase(leaf)!=1 || !restored.findLeafPosition(leaf))
                throw OrchardStateLookupError(Status::Corruption);
        }
    }
    if(!removed.empty() || !added.empty())throw OrchardStateLookupError(Status::Corruption);
}
void CheckStoredFilter(const ChainDB& db,const OrchardBlockContext& context,
    const OrchardBlockCandidate& block,const UndoRecord& undo) {
    std::map<OutPoint,std::vector<uint8_t>> scripts_by_coin;
    std::vector<std::vector<uint8_t>> scripts;
    for(const auto& coin:undo.spent)
        scripts_by_coin.emplace(OutPoint(TxId(coin.prev_txid),coin.prev_vout),coin.scriptPubKey);
    for(const auto& tx:block.Transactions()) {
        const auto add=[&](uint32_t n,const std::vector<uint8_t>& script) {
            scripts_by_coin.emplace(OutPoint(tx.GetTxid(),n),script);
            if(!script.empty() && script.front()!=0x6a)scripts.push_back(script);
        };
        if(tx.IsOrchard()) {
            const auto& outputs=tx.Orchard().Outputs();
            for(size_t i=0;i<outputs.size();++i)add(uint32_t(i),outputs[i].script_pub_key);
        } else {
            const auto& outputs=tx.Historical().vout;
            for(size_t i=0;i<outputs.size();++i)add(uint32_t(i),outputs[i].scriptPubKey);
        }
    }
    const auto spent_script=[&](const OutPoint& point) {
        const auto it=scripts_by_coin.find(point);
        if(it==scripts_by_coin.end())throw OrchardStateLookupError(Status::Corruption);
        if(!it->second.empty())scripts.push_back(it->second);
    };
    for(size_t i=1;i<block.Transactions().size();++i) {
        const auto& tx=block.Transactions()[i];
        if(tx.IsOrchard())for(const auto& in:tx.Orchard().Inputs()) {
            uint256 hash;std::copy(in.txid_wire.begin(),in.txid_wire.end(),hash.begin());
            spent_script(OutPoint(TxId(hash),in.output_index));
        } else for(const auto& in:tx.Historical().vin)spent_script(OutPoint(in.prevout.txid,in.prevout.vout));
    }
    const auto filter=GCSFilter::Build(scripts,context.parent_hash);
    const auto stored_filter=RequiredLocal(db.getBlockFilter(context.block_hash));
    std::string filter_error;
    if(stored_filter.data!=filter.encoded_data || stored_filter.element_count!=filter.element_count ||
        !ValidateFilterCommitment(block.Transactions()[0].Historical(),filter.GetHash(),context.height,
            dinero::Params().coinbase_structure_activation_height,filter_error))
        throw OrchardStateLookupError(Status::Corruption);
}
}
storage::LegacyRetirementRecord DeriveSelectedLegacyRetirementUnderLock(
    const ChainDB& db,const BlockStorage* blocks,uint32_t maximum_epoch_blocks) {
    const auto accounting=DeriveSelectedLegacyPoolAccountingUnderLock(db,blocks,maximum_epoch_blocks);
    const auto& params=Params();
    storage::LegacyRetirementRecord result;
    result.network_code=params.name=="mainnet"?0:params.name=="testnet"?1:params.name=="regtest"?2:0xff;
    if (result.network_code==0xff || !uint256::FromHex(params.genesis_hash,result.genesis) ||
        result.genesis.IsNull() || params.orchard_activation_height!=accounting.parent_height+1 ||
        accounting.epoch_height>=params.orchard_activation_height)
        throw OrchardStateLookupError(Status::Invalid);
    result.branch_id=params.orchard_branch_id;result.activation_height=params.orchard_activation_height;
    result.legacy_epoch_height=accounting.epoch_height;result.boundary_parent=accounting.parent_hash;
    result.retired_value=accounting.value_una;
    for (const auto status : {db.getLegacyRetirementState().status(), db.getOrchardState().status()}) {
        if (status==Status::Ok) throw OrchardStateLookupError(Status::Corruption);
        if (status!=Status::NotFound) throw OrchardStateLookupError(status);
    }
    FillFrozenLegacy(db,result,accounting.parent_height,accounting.parent_hash);
    if (IsStateCommitmentActive(accounting.parent_height,params.state_commitment_activation_height)) {
        const auto body=RequiredLocal(storage::ReadArchivalBlock(db,blocks,accounting.parent_hash));
        bool mutated=false;
        if (body.vtx.empty() || !body.vtx.front().IsCoinbase() ||
            body.GetHash()!=accounting.parent_hash ||
            ComputeMerkleRoot(body.vtx,&mutated)!=body.header.merkle_root || mutated)
            throw OrchardStateLookupError(Status::Corruption);
        const auto commitment=FindStateCommitment(body.vtx.front());
        if (commitment.status!=StateCommitmentStatus::Ok || commitment.root!=result.legacy_state_root)
            throw OrchardStateLookupError(Status::Corruption);
    }
    const auto tip=RequiredLocal(db.getTip()),validated=RequiredLocal(db.getValidatedTip());
    if (tip.height!=int(accounting.parent_height) || validated.height!=tip.height ||
        tip.hash!=accounting.parent_hash || validated.hash!=tip.hash)
        throw OrchardStateLookupError(Status::Corruption);
    return result;
}
void CheckLegacyRetirementContentsUnderLock(const ChainDB& db,
    const storage::LegacyRetirementRecord& record) {
    const auto& p=Params();
    uint256 genesis;
    const uint8_t network=p.name=="mainnet"?0:p.name=="testnet"?1:p.name=="regtest"?2:0xff;
    if(network==0xff || !uint256::FromHex(p.genesis_hash,genesis) || genesis.IsNull() ||
        record.network_code!=network || record.genesis!=genesis ||
        record.branch_id!=p.orchard_branch_id || record.activation_height!=p.orchard_activation_height ||
        !record.activation_height || record.activation_height==UINT32_MAX ||
        record.legacy_epoch_height>=record.activation_height || record.retired_value>orchard::kMaxMoneyUna ||
        record.boundary_parent.IsNull()) throw OrchardStateLookupError(Status::Corruption);
    for(const auto status:{db.getLegacyRetirementState().status(),db.getOrchardState().status()})
        if(status!=Status::NotFound) throw OrchardStateLookupError(status==Status::Ok?Status::Corruption:status);
    auto stored=record;
    FillFrozenLegacy(db,stored,record.activation_height-1,record.boundary_parent);
    if(stored!=record) throw OrchardStateLookupError(Status::Corruption);
}
void CheckLegacyRetirementBeforeImageUnderLock(const ChainDB& db,
    const storage::LegacyRetirementRecord& record) {
    CheckLegacyRetirementContentsUnderLock(db,record);
    const auto tip=RequiredLocal(db.getTip());
    if(tip.height<0 || uint64_t(tip.height)+1!=record.activation_height ||
        tip.hash!=record.boundary_parent)
        throw OrchardStateLookupError(Status::Corruption);
}
void CheckPreparedLegacyRetirementUnderLock(const ChainDB& db,
    const storage::LegacyRetirementRecord& record) {
    CheckLegacyRetirementBeforeImageUnderLock(db,record);
    const auto tip=RequiredLocal(db.getTip()),validated=RequiredLocal(db.getValidatedTip());
    if(validated.height!=tip.height || validated.hash!=tip.hash)
        throw OrchardStateLookupError(Status::Corruption);
}
OrchardBlockCandidate ReadStoredOrchardBlock(const ChainDB& db,const uint256& hash,
    bool require_witness_commitment,const BlockStorage* archival_blocks) {
    auto bytes=db.getBlockEncoding(hash);
    // Missing embedded bytes may use the indexed flatfile. Never hide an I/O
    // error or corrupt embedded body by silently selecting another source.
    if(bytes.status()==Status::NotFound && archival_blocks) {
        const auto metadata=db.getHeaderMetadata(hash);
        if(!metadata.ok())throw OrchardStateLookupError(metadata.status());
        if(metadata->data_size==0)throw OrchardStateLookupError(Status::NotFound);
        const auto raw=archival_blocks->readBlockBytes(
            FilePosition(metadata->file_number,metadata->data_pos,metadata->data_size));
        if(!raw.ok())throw OrchardStateLookupError(raw.status());
        bytes=std::vector<uint8_t>(raw->begin(),raw->end());
    }
    if(!bytes.ok())throw OrchardStateLookupError(bytes.status());
    const auto block=[&] {
        try{return OrchardBlockCandidate::DecodeExact(*bytes);}
        catch(const std::invalid_argument&){throw OrchardStateLookupError(Status::Corruption);}
        catch(const orchard::BackendError& e){throw OrchardStateLookupError(
            e.Status()==DINERO_ORCHARD_PANIC?Status::Internal:Status::Corruption);}
    }();
    std::string error;
    if(block.Header().GetHash()!=hash || !block.Header().IsReservedValid() ||
        !block.CheckSizeLimits(error) || !block.CheckIdentityCommitments(require_witness_commitment,error))
        throw OrchardStateLookupError(Status::Corruption);
    return block;
}
PreparedOrchardState StageOrchardBlockUnderChainstateLock(ChainDB& db,
    const ChainWriteToken& token, const OrchardBlockContext& context,
    const OrchardBlockCandidate& block, bool require_witness_commitment,
    std::span<const VerifiedOrchardAuthorizations> transactions, rocksdb::WriteBatch& batch,
    ShieldedFormatRule rule) {
    if (context.activation_height == UINT32_MAX || context.activation_height == 0 ||
        context.height < context.activation_height) throw OrchardStateError(OrchardStateErrorCode::Inactive);
    if (block.Header().GetHash() != context.block_hash || block.Header().prev_block_hash != context.parent_hash)
        throw OrchardStateError(OrchardStateErrorCode::Context);
    std::string body_error;
    if (!block.Header().IsReservedValid() || !block.CheckSizeLimits(body_error) ||
        !block.CheckIdentityCommitments(require_witness_commitment, body_error))
        throw OrchardStateError(OrchardStateErrorCode::BlockBody);
    std::set<TxId> ids;
    size_t checked = 0;
    for (size_t i = 0; i < block.Transactions().size(); ++i) {
        const auto& tx = block.Transactions()[i];
        if (!ids.insert(tx.GetTxid()).second) throw OrchardStateError(OrchardStateErrorCode::DuplicateTransaction);
        if (tx.IsOrchard()) {
            // Compare full canonical bytes, including transparent witnesses.
            // A valid subset or reordered list cannot produce a partial update.
            if (checked == transactions.size() ||
                tx.Orchard().CanonicalBytes() != transactions[checked].Orchard().CanonicalBytes())
                throw OrchardStateError(OrchardStateErrorCode::AuthorizationCoverage);
            ++checked;
        } else {
            const auto& old = tx.Historical();
            if (Transaction::IsShieldedVersion(old.version) || !old.shielded_bundle_bytes.empty())
                throw OrchardStateError(OrchardStateErrorCode::RetiredLegacyPool);
            if (i != 0 && old.IsCoinbase()) throw OrchardStateError(OrchardStateErrorCode::BlockBody);
        }
    }
    if (checked != transactions.size()) throw OrchardStateError(OrchardStateErrorCode::AuthorizationCoverage);
    const auto tip = db.getTip();
    if (!tip.ok()) throw OrchardStateLookupError(tip.status());
    if (context.height == 0 || tip->height < 0 ||
        static_cast<uint32_t>(tip->height) != context.height - 1 || tip->hash != context.parent_hash)
        throw OrchardStateError(OrchardStateErrorCode::Context);
    const auto stored = db.getOrchardState();
    std::optional<storage::OrchardStoredState> parent;
    if (stored.ok()) parent = stored.value();
    else if (stored.status() != Status::NotFound) throw OrchardStateLookupError(stored.status());
    if (parent) {
        // The committed tip itself must be represented in anchor history.
        // A missing local row is not an unknown anchor supplied by a peer.
        const auto refs = db.getOrchardAnchorReferences(parent->anchor);
        if (!refs.ok()) throw OrchardStateLookupError(
            refs.status() == Status::NotFound ? Status::Corruption : refs.status());
    }
    OrchardStateLookups lookups{
        [&](const uint256& root) -> StatusOr<bool> {
            const auto references = db.getOrchardAnchorReferences(root);
            if (references.status() == Status::NotFound) return false;
            if (!references.ok()) return references.status();
            return references.value() > 0;
        },
        [&](const uint256& nullifier) -> StatusOr<bool> {
            const auto owner = db.getOrchardNullifierOwner(nullifier);
            if (owner.status() == Status::NotFound) return false;
            if (!owner.ok()) return owner.status();
            return true;
        }};
    const auto prepared = [&] {
        try {
            return PrepareOrchardStateTransition(context, parent, transactions, lookups, rule);
        } catch (const OrchardStateError& e) {
            // These bytes came from our committed database. Quarantine/recover
            // local state rather than marking the candidate block invalid.
            if (e.Code() == OrchardStateErrorCode::ParentState)
                throw OrchardStateLookupError(Status::Corruption);
            throw;
        }
    }();
    const auto staged = db.stageOrchardConnect(token, prepared.Parent(), prepared.Next(),
        prepared.Nullifiers(), prepared.Flows(), batch);
    if (staged != Status::Ok) throw OrchardStateLookupError(staged);
    return prepared;
}

static StagedOrchardBlock StageOrchardCoinsAndStateImpl(ChainDB& db,
    const ChainWriteToken& token, const OrchardBlockContext& context,
    const OrchardBlockCandidate& block, const OrchardBranchMtpLookup& mtp,
    bool require_witness_commitment, rocksdb::WriteBatch& batch,
    const ValidatedOrchardBlock* detached,const ChainStateView* compact_view=nullptr,
    ShieldedFormatRule rule=ShieldedFormatRule::Block) {
    EmptyBatchGuard guard(batch);
    const auto tip=db.getTip();
    if (!tip.ok()) throw OrchardStateLookupError(tip.status());
    if (context.height==0 || tip->height<0 || uint32_t(tip->height)!=context.height-1 || tip->hash!=context.parent_hash)
        throw OrchardStateError(OrchardStateErrorCode::Context);
    const DatabaseCoins view(db,static_cast<uint32_t>(tip->height));
    // Both adapters check exact wire/profile and every parent before-image
    // before supplying a sealed detached result to this private helper.
    auto coins=detached?detached->Coins():
        PrepareOrchardBlockCoinsUnderChainstateLock(block,context,compact_view?*compact_view:view,mtp,require_witness_commitment,rule);
    auto state=[&] {
        if(!detached) return StageOrchardBlockUnderChainstateLock(db,token,context,block,
            require_witness_commitment,coins.Authorizations(),batch,rule);
        const auto& prepared=detached->State();
        StorageCheck(db.stageOrchardConnect(token,prepared.Parent(),prepared.Next(),
            prepared.Nullifiers(),prepared.Flows(),batch));
        return prepared;
    }();
    auto undo=BuildOrchardCoinUndo(coins);
    for (const auto& change:coins.Changes()) {
        if (change.after) {
            if(!compact_view)StorageCheck(db.putCoin(token,change.outpoint.txid.AsUint256(),change.outpoint.vout,StoredCoin(*change.after),&batch));
        } else if(!compact_view)StorageCheck(db.deleteCoin(token,change.outpoint.txid.AsUint256(),change.outpoint.vout,&batch));
    }
    // Reconnection may encounter a retained conventional undo row. It must
    // describe this exact transition; never overwrite different local history.
    const auto existing=db.getUndo(context.block_hash);
    if (existing.ok()) {
        if (existing->Serialize()!=undo.Serialize()) throw OrchardStateLookupError(Status::Corruption);
    } else if (existing.status()!=Status::NotFound) throw OrchardStateLookupError(existing.status());
    StorageCheck(db.putUndo(token,context.block_hash,undo,&batch));
    guard.Keep();
    return {std::move(coins),std::move(state),std::move(undo)};
}

StagedOrchardBlock StageOrchardBlockCoinsAndStateUnderChainstateLock(ChainDB& db,
    const ChainWriteToken& token,const OrchardBlockContext& context,
    const OrchardBlockCandidate& block,const OrchardBranchMtpLookup& mtp,
    bool witness,rocksdb::WriteBatch& batch) {
    return StageOrchardCoinsAndStateImpl(db,token,context,block,mtp,witness,batch,nullptr);
}

// Freshness checks against the selected durable parent, before any batch effect.
// The detached result originates only from complete private branch validation.
static void CheckValidatedOrchardParentImpl(const ChainDB& db,const OrchardBlockContext& context,
    const OrchardBlockCandidate& block,const BlockHeader& parent,const std::vector<uint8_t>& root,
    const ChainStateView& view,
    const OrchardBranchMtpLookup& mtp,bool witness,const ValidatedOrchardBlock& checked,
    bool inverse=false) {
    const auto refuse=[] {throw OrchardStateLookupError(Status::Corruption,"connect/detached-parent");};
    const auto& bound=checked.Context();
    if(!checked.MatchesProfile() || !checked.MatchesWire(block) || witness!=checked.WitnessRequired() ||
        bound.height!=context.height || bound.block_hash!=context.block_hash ||
        bound.parent_hash!=context.parent_hash || bound.activation_height!=context.activation_height ||
        bound.domain.network_code!=context.domain.network_code ||
        bound.domain.genesis_wire!=context.domain.genesis_wire || bound.domain.branch_id!=context.domain.branch_id ||
        checked.ParentHeader().SerializeForHash()!=parent.SerializeForHash()) refuse();
    if(root.size()!=32 || !std::equal(root.begin(),root.end(),checked.ParentForestRoot().begin()))refuse();
    const auto current=db.getOrchardState();
    if(inverse) {
        // The selected child and its retained inverse must reproduce the same
        // parent against which detached authorization completed. A matching
        // header/catalog alone cannot authorize reuse of another state owner.
        if(!current.ok())throw OrchardStateLookupError(current.status());
        if(*current!=checked.State().Next() ||
            RequiredLocal(db.getOrchardUndoParent(*current))!=checked.State().Parent() ||
            RequiredLocal(db.previewOrchardDisconnectCommitmentSets(*current))!=checked.ParentMembership() ||
            RequiredLocal(db.getLegacyRetirementState()).record!=checked.Retirement())refuse();
    } else if(checked.State().Parent()) {
        if(!current.ok())throw OrchardStateLookupError(current.status());
        if(*current!=*checked.State().Parent() ||
            RequiredLocal(db.getOrchardCommitmentSets(*current))!=checked.ParentMembership())refuse();
    } else {
        if(current.ok())refuse();
        if(current.status()!=Status::NotFound)throw OrchardStateLookupError(current.status());
    }
    // Ephemeral outputs have no net change entry but must also have been
    // absent in the parent. Check all ordered creations, not just net changes.
    std::set<OutPoint> created;
    for(const auto& tx:checked.Coins().Transactions())for(const auto& [point,coin]:tx.created) {
        (void)coin;
        if(!created.insert(point).second)refuse();
        const auto stored=view.getCoin(point);
        if(stored.ok())refuse();
        if(stored.status()!=Status::NotFound)throw OrchardStateLookupError(stored.status());
    }
    for(const auto& tx:checked.Coins().Transactions())for(const auto& [point,expected]:tx.spent) {
        if(created.contains(point))continue;
        const auto stored=view.getCoin(point);
        if(!stored.ok())throw OrchardStateLookupError(stored.status());
        if(stored->value!=expected.value || stored->scriptPubKey!=expected.scriptPubKey ||
            stored->height!=expected.height || stored->isCoinbase!=expected.isCoinbase ||
            stored->is_confidential!=expected.is_confidential || stored->commitment!=expected.commitment)refuse();
    }
    for(const auto& [height,time]:checked.BranchMtp()) {
        const auto current_time=mtp?mtp(height):std::nullopt;
        if(!current_time || *current_time!=time)refuse();
    }
}

void CheckValidatedOrchardParentUnderLock(const ChainDB& db,const OrchardBlockContext& context,
    const OrchardBlockCandidate& block,const BlockHeader& parent,const UtreexoForest& forest,
    const OrchardBranchMtpLookup& mtp,bool witness,const ValidatedOrchardBlock& checked) {
    const DatabaseCoins view(db,context.height-1);
    CheckValidatedOrchardParentImpl(db,context,block,parent,forest.getCommitment(),view,mtp,witness,checked);
}
void CheckValidatedOrchardCompactParentUnderLock(const ChainDB& db,const OrchardBlockContext& context,
    const OrchardBlockCandidate& block,const BlockHeader& parent,const storage::catalog::State& selected,
    const OrchardBranchMtpLookup& mtp,bool witness,const ValidatedOrchardBlock& checked) {
    const auto stump=UtreexoStump::deserialize(selected.stump);
    CheckOrchardCatalogStump(db,selected,context,parent,context.height-1,stump);
    const auto view=CaptureOrchardCatalogCoins(block,context,parent,selected,[&](const auto& id) {
        return RequiredLocal(db.getOrchardCatalogNode(id));
    });
    CheckValidatedOrchardParentImpl(db,context,block,parent,stump.getCommitment(),view,mtp,witness,checked);
}

std::vector<OrchardCoinChange> StageOrchardBlockCoinsAndStateDisconnectUnderChainstateLock(ChainDB& db,
    const ChainWriteToken& token, const OrchardBlockContext& context,
    const OrchardBlockCandidate& block, bool require_witness_commitment, rocksdb::WriteBatch& batch) {
    EmptyBatchGuard guard(batch);
    const auto tip=db.getTip();
    if (!tip.ok()) throw OrchardStateLookupError(tip.status());
    if (context.height==0 || context.activation_height==0 || context.activation_height==UINT32_MAX || context.height<context.activation_height ||
        tip->height<0 || uint32_t(tip->height)!=context.height || tip->hash!=context.block_hash ||
        block.Header().GetHash()!=context.block_hash || block.Header().prev_block_hash!=context.parent_hash)
        throw OrchardStateError(OrchardStateErrorCode::Context);
    const auto corrupt=[] { throw OrchardStateLookupError(Status::Corruption); };
    std::string error;
    if (!block.Header().IsReservedValid() || !block.CheckIdentityCommitments(require_witness_commitment,error)) corrupt();
    const auto state=db.getOrchardState();
    if (!state.ok()) throw OrchardStateLookupError(state.status()==Status::NotFound?Status::Corruption:state.status());
    if (state->height!=context.height || state->block_hash!=context.block_hash) corrupt();
    const auto undo=db.getUndo(context.block_hash);
    if (!undo.ok()) throw OrchardStateLookupError(undo.status()==Status::NotFound?Status::Corruption:undo.status());
    const auto model=CheckUndoBody(block,context.height,*undo);
    const auto& created=model.created;const auto& spent=model.spent;
    const auto& expected_created=model.expected_created;const auto& expected_spent=model.expected_spent;
    const DatabaseCoins current(db,context.height);
    for (const auto& [point,expected]:created) {
        const auto coin=current.getCoin(point);
        if (!coin.ok() && coin.status()!=Status::NotFound) throw OrchardStateLookupError(coin.status());
        if (spent.contains(point)) { if (coin.ok()) corrupt(); continue; }
        if (!coin.ok() || coin->value!=expected.value || coin->scriptPubKey!=expected.scriptPubKey ||
            coin->height!=expected.height || coin->isCoinbase!=expected.isCoinbase ||
            coin->is_confidential || !coin->commitment.empty()) corrupt();
    }
    for (const auto& point:expected_spent) {
        const auto coin=current.getCoin(point);
        if (coin.ok()) corrupt();
        if (coin.status()!=Status::NotFound) throw OrchardStateLookupError(coin.status());
    }
    StorageCheck(db.stageOrchardDisconnect(token,*state,batch));
    std::vector<OrchardCoinChange> changes;
    changes.reserve(expected_created.size()+undo->spent.size());
    for (const auto& point:expected_created) {
        StorageCheck(db.deleteCoin(token,point.txid.AsUint256(),point.vout,&batch));
        changes.push_back({point,created.at(point),std::nullopt});
    }
    for (const auto& coin:undo->spent) {
        const UTXOEntry restored(AmountUna::Una(coin.value),coin.scriptPubKey,coin.height,coin.is_coinbase);
        StorageCheck(db.putCoin(token,coin.prev_txid,coin.prev_vout,StoredCoin(restored),&batch));
        changes.push_back({OutPoint(TxId(coin.prev_txid),coin.prev_vout),std::nullopt,restored});
    }
    guard.Keep();
    return changes;
}

namespace {
struct CompactTransition {
    UtreexoStump after;
    UtreexoDelta delta;
    const auto& After() const { return after; }
    const auto& Delta() const { return delta; }
    bool MatchesHeader(const BlockHeader& header) const {
        const auto root=after.getCommitment();
        return root.size()==32&&std::equal(root.begin(),root.end(),header.utreexo_root.begin());
    }
};
CompactTransition PrepareCompactTransition(const OrchardBlockCandidate& block,
    const PreparedOrchardBlockCoins& coins,const BlockHeader& parent,const UtreexoStump& stump) {
    const auto reject=[] {throw OrchardStateError(OrchardStateErrorCode::BlockBody);};
    if(!IsUtreexoCanonicalRootsActive(coins.Height())||
        !IsUtreexoCanonicalRootsActive(coins.Height()-1)||!block.Utreexo()||
        coins.BlockHash()!=block.Header().GetHash()||coins.ParentHash()!=parent.GetHash())reject();
    const auto& proof=block.Utreexo()->spend_proof;
    const auto root=stump.getCommitment();
    if(root.size()!=32||!std::equal(root.begin(),root.end(),parent.utreexo_root.begin())||
        block.Utreexo()->accumulator_root_before!=root||
        proof.targets.size()!=proof.positions.size())reject();
    std::map<UtreexoHash,uint64_t> positions;
    for(size_t i=0;i<proof.targets.size();++i)
        if(!positions.emplace(proof.targets[i],proof.positions[i]).second)reject();
    std::set<OutPoint> created,spent;
    for(const auto& tx:coins.Transactions()) {
        for(const auto& [point,coin]:tx.created)created.insert(point);
        for(const auto& [point,coin]:tx.spent)spent.insert(point);
    }
    const auto leaf=[](const OutPoint& point,const UTXOEntry& coin) {
        return HashUTXOForCreationHeight(point.txid.AsUint256(),point.vout,
            coin.value.GetUna(),coin.scriptPubKey,coin.height,coin.isCoinbase);
    };
    UtreexoDelta delta;delta.numLeavesBefore=stump.getNumLeaves();
    for(const auto& tx:coins.Transactions())for(const auto& [point,coin]:tx.spent) {
        if(created.contains(point))continue;
        const auto hash=leaf(point,coin);const auto at=positions.find(hash);
        if(at==positions.end())reject();
        delta.recordDelete(at->second,hash);positions.erase(at);
    }
    if(!positions.empty())reject();
    std::vector<UtreexoHash> additions;
    for(const auto& tx:coins.Transactions())for(const auto& [point,coin]:tx.created) {
        if(spent.contains(point))continue;
        additions.push_back(leaf(point,coin));
    }
    const UtreexoHash expected(block.Header().utreexo_root.begin(),block.Header().utreexo_root.end());
    auto next=OrchardCanonicalStumpTransition(stump,proof,additions,expected);
    if(!next)reject();
    for(size_t i=0;i<additions.size();++i)delta.recordAdd(additions[i],delta.numLeavesBefore+i);
    return {std::move(*next),std::move(delta)};
}
} // namespace

void CheckOrchardCompactBlockUtreexoProof(const OrchardBlockCandidate& block,
    const PreparedOrchardBlockCoins& coins,const BlockHeader& parent,const UtreexoStump& stump) {
    (void)PrepareCompactTransition(block,coins,parent,stump);
}
void CheckOrchardFrozenLegacyUnderLock(const ChainDB& db,const storage::LegacyRetirementRecord& record,
    const OrchardBlockContext& context,uint32_t height,const uint256& hash){
    CheckFrozenLegacy(db,record,context,height,hash);
}

UtreexoStump DeriveOrchardCompactBlockStump(const OrchardBlockCandidate& block,
    const PreparedOrchardBlockCoins& coins,const BlockHeader& parent,const UtreexoStump& stump) {
    return PrepareCompactTransition(block,coins,parent,stump).after;
}
void StageOrchardSnapshotJournal(const OrchardBlockContext& context,const BlockHeader& header,
    const arith_uint256& work,const storage::OrchardStoredState& state,const UtreexoStump& stump,
    rocksdb::WriteBatch& batch) {
    StorageCheck(batch.Put(CommitKey(context.height,context.block_hash),
        CommitRecord(context,header,work,stump,state)).ok()?Status::Ok:Status::Internal);
}

template<class Accumulator>
static auto StageOrchardChainstateConnectImpl(ChainDB& db,
    const ChainWriteToken& token,const OrchardBlockContext& context,const OrchardBlockCandidate& block,
    const BlockHeader& parent,const Accumulator& forest,const OrchardBranchMtpLookup& mtp,
    bool require_witness_commitment,bool checkpoint,rocksdb::WriteBatch& batch,
    const std::optional<storage::LegacyRetirementRecord>& authenticated_boundary,
    const ValidatedOrchardBlock* detached,const OrchardCandidateCoinView* compact_view,
    const storage::catalog::State* parent_catalog,const OrchardSelectedConsistency* consistency=nullptr,
    ShieldedFormatRule rule=ShieldedFormatRule::Block) {
    constexpr bool compact=std::is_same_v<Accumulator,UtreexoStump>;
    if(compact!=bool(compact_view)||(compact&&checkpoint)||(!compact&&consistency))
        throw OrchardStateLookupError(Status::Invalid);
    const char* operation="connect/header-and-markers";
    try {
    EmptyBatchGuard guard(batch);
    if(context.height==0 || context.height>INT32_MAX || parent.GetHash()!=context.parent_hash)
        throw OrchardStateError(OrchardStateErrorCode::Context);
    const auto parent_work=StoredHeaderWork(db,parent,context.height-1);
    const auto work=StoredHeaderWork(db,block.Header(),context.height);
    CheckStateMarkers(db,context.height-1,context.parent_hash,parent.utreexo_root,consistency);
    if(RequiredLocal(db.getTip()).work!=parent_work || work<=parent_work)
        throw OrchardStateLookupError(Status::Corruption);
    operation="connect/active-transaction-index";
    // This path owns active transaction indexing. A prior row would need an
    // explicit undo policy; never silently overwrite an unrelated location.
    for(const auto& tx:block.Transactions()) {
        const auto location=db.getTxLocation(tx.GetTxid().AsUint256());
        if(location.ok())throw OrchardStateLookupError(Status::AlreadyExists);
        if(location.status()!=Status::NotFound)throw OrchardStateLookupError(location.status());
    }
    operation="connect/coins-and-orchard-state";
    if(detached) {
        if constexpr(compact)
            CheckValidatedOrchardParentImpl(db,context,block,parent,forest.getCommitment(),
                *compact_view,mtp,require_witness_commitment,*detached);
        else CheckValidatedOrchardParentUnderLock(db,context,block,parent,forest,mtp,require_witness_commitment,*detached);
    }
    auto prepared=StageOrchardCoinsAndStateImpl(db,token,context,block,mtp,
        require_witness_commitment,batch,detached,compact_view,rule);
    operation="connect/filter-and-parent-journal";
    const auto filter=CheckOrchardBlockFilter(block,prepared.coins);
    if(prepared.orchard.Parent())CheckCommitRecord(db,ParentContext(context,parent),parent,parent_work,
        forest,*prepared.orchard.Parent());
    operation="connect/retirement-parent";
    std::optional<storage::LegacyRetirementState> retired_parent;
    storage::LegacyRetirementRecord retirement;
    if (context.height==context.activation_height) {
        if (!authenticated_boundary || prepared.orchard.Parent() ||
            authenticated_boundary->boundary_parent!=context.parent_hash)
            throw OrchardStateLookupError(Status::Invalid);
        retirement=*authenticated_boundary;
    } else {
        if (authenticated_boundary) throw OrchardStateLookupError(Status::Invalid);
        retired_parent=RequiredLocal(db.getLegacyRetirementState());
        if (retired_parent->height!=context.height-1 || retired_parent->block_hash!=context.parent_hash ||
            retired_parent->parent_hash!=parent.prev_block_hash || !prepared.orchard.Parent())
            throw OrchardStateLookupError(Status::Corruption);
        retirement=retired_parent->record;
    }
    if(detached && detached->Retirement()!=retirement)
        throw OrchardStateLookupError(Status::Corruption,"connect/detached-retirement");
    operation="connect/frozen-legacy";
    CheckFrozenLegacy(db,retirement,context,context.height-1,context.parent_hash);
    operation="connect/parent-body-and-root";
    if (prepared.orchard.Parent()) {
        const auto parent_body=ReadStoredOrchardBlock(db,context.parent_hash,require_witness_commitment);
        CheckRoot(parent_body,StateRoot(db,ParentContext(context,parent),retirement,*prepared.orchard.Parent(),
            RequiredLocal(db.getOrchardCommitmentSets(*prepared.orchard.Parent()))),true);
    }
    operation="connect/next-root";
    if (prepared.orchard.Next().pool_balance>orchard::kMaxMoneyUna-retirement.retired_value)
        throw OrchardStateError(OrchardStateErrorCode::PoolBalance);
    CheckRoot(block,StateRoot(db,context,retirement,prepared.orchard.Next(),
        RequiredLocal(db.previewOrchardCommitmentSets(prepared.orchard.Parent(),prepared.orchard.Next(),
            prepared.orchard.Nullifiers())),parent_catalog),false);
    operation="connect/forest-transition";
    auto transition=[&] {
        try {
            if constexpr(compact)return PrepareCompactTransition(block,prepared.coins,parent,forest);
            else return PrepareOrchardForestTransition(prepared.coins,parent,forest);
        }
        catch(const OrchardForestError&){throw OrchardStateLookupError(Status::Corruption);}
    }();
    if(!transition.MatchesHeader(block.Header()))throw OrchardStateError(OrchardStateErrorCode::BlockBody);
    operation="connect/utreexo-proof";
    // The completed detached result binds the exact proof suffix and parent.
    // Callers without that private result retain the full verifier.
    try {
        if constexpr(!compact) {
            if(!detached)CheckOrchardBlockUtreexoProof(block,prepared.coins,parent,forest);
        }
    }
    catch(const OrchardForestError& e) {
        if(e.Code()!=OrchardForestErrorCode::Proof)throw OrchardStateLookupError(Status::Corruption);
        throw OrchardStateError(OrchardStateErrorCode::BlockBody);
    }
    operation="connect/retained-delta";
    std::string delta,error;
    if(!SerializeUtreexoDelta(transition.Delta(),delta,error))throw OrchardStateLookupError(Status::Corruption);
    const auto key=MakeUtreexoDeltaUndoKey(context.block_hash);
    std::string existing;const auto status=db.getRaw(key,existing);
    if(status==Status::Ok) {if(existing!=delta)throw OrchardStateLookupError(Status::Corruption);}
    else if(status!=Status::NotFound)throw OrchardStateLookupError(status);
    batch.Put(key,delta);
    operation="connect/checkpoint";
    if(checkpoint)StorageCheck(db.putUtreexoCheckpointWithChecksum(token,int(context.height),transition.After().serialize(),&batch));
    operation="connect/retained-filter";
    const auto retained_filter=db.getBlockFilter(context.block_hash);
    if(retained_filter.ok()) {
        if(retained_filter->data!=filter.encoded_data || retained_filter->element_count!=filter.element_count)
            throw OrchardStateLookupError(Status::Corruption);
    } else if(retained_filter.status()!=Status::NotFound)throw OrchardStateLookupError(retained_filter.status());
    StorageCheck(db.putBlockFilter(token,context.block_hash,filter.encoded_data,filter.element_count,&batch));
    operation="connect/stored-body";
    StorageCheck(db.stageOrchardBlock(token,block,require_witness_commitment,batch));
    operation="connect/transaction-index-write";
    for(size_t i=0;i<block.Transactions().size();++i)
        StorageCheck(db.putTxIndex(token,block.Transactions()[i].GetTxid().AsUint256(),context.block_hash,uint32_t(i),&batch));
    operation="connect/retained-journal";
    const auto journal=CommitRecord(context,block.Header(),work,transition.After(),prepared.orchard.Next());
    std::string retained;const auto journal_status=db.getRaw(CommitKey(context.height,context.block_hash),retained);
    if(journal_status==Status::Ok && retained!=journal)throw OrchardStateLookupError(Status::Corruption);
    if(journal_status!=Status::Ok && journal_status!=Status::NotFound)throw OrchardStateLookupError(journal_status);
    StorageCheck(batch.Put(CommitKey(context.height,context.block_hash),journal).ok()?Status::Ok:Status::Internal);
    operation="connect/retirement-write";
    StorageCheck(db.stageLegacyRetirementConnect(token,retired_parent,
        {retirement,context.height,context.block_hash,context.parent_hash},batch,consistency));
    operation="connect/marker-write";
    StageMarkers(db,token,block.Header(),context.height,work,batch,consistency);
    guard.Keep();
    if constexpr(compact)return StagedOrchardCompactChainstate{std::move(prepared),std::move(transition.after)};
    else return StagedOrchardChainstate{std::move(prepared),std::move(transition)};
    } catch(const OrchardStateLookupError& error) {
        if(error.Operation())throw;
        throw OrchardStateLookupError(error.SourceStatus(),operation);
    }
}


StagedOrchardChainstate StageOrchardChainstateConnectUnderLock(ChainDB& db,
    const ChainWriteToken& token,const OrchardBlockContext& context,const OrchardBlockCandidate& block,
    const BlockHeader& parent,const UtreexoForest& forest,const OrchardBranchMtpLookup& mtp,
    bool witness,bool checkpoint,rocksdb::WriteBatch& batch,
    const std::optional<storage::LegacyRetirementRecord>& boundary,const ValidatedOrchardBlock* detached,
    const storage::catalog::State* parent_catalog,ShieldedFormatRule rule) {
    return StageOrchardChainstateConnectImpl(db,token,context,block,parent,forest,mtp,
        witness,checkpoint,batch,boundary,detached,nullptr,parent_catalog,nullptr,rule);
}
StagedOrchardCompactChainstate StageOrchardCompactChainstateConnectUnderLock(ChainDB& db,
    const ChainWriteToken& token,const OrchardBlockContext& context,const OrchardBlockCandidate& block,
    const BlockHeader& parent,const storage::catalog::State& selected,const OrchardBranchMtpLookup& mtp,
    bool witness,rocksdb::WriteBatch& batch,
    const std::optional<storage::LegacyRetirementRecord>& boundary,const ValidatedOrchardBlock* detached,
    const OrchardSelectedConsistency* consistency) {
    const auto stump=UtreexoStump::deserialize(selected.stump);
    CheckOrchardCatalogStump(db,selected,context,parent,context.height-1,stump);
    const auto view=CaptureOrchardCatalogCoins(block,context,parent,selected,[&](const auto& id) {
        return RequiredLocal(db.getOrchardCatalogNode(id));
    });
    return StageOrchardChainstateConnectImpl(db,token,context,block,parent,stump,mtp,
        witness,false,batch,boundary,detached,&view,&selected,consistency);
}

template<class Accumulator>
static auto StageOrchardChainstateDisconnectImpl(ChainDB& db,
    const ChainWriteToken& token,const OrchardBlockContext& context,const OrchardBlockCandidate& block,
    const BlockHeader& parent,const Accumulator& forest,bool require_witness_commitment,
    rocksdb::WriteBatch& batch,const storage::catalog::State* compact_parent,
    const OrchardBranchMtpLookup* compact_mtp,const ValidatedOrchardBlock* detached,
    const OrchardSelectedConsistency* consistency=nullptr) {
    constexpr bool compact=std::is_same_v<Accumulator,UtreexoStump>;
    if(compact!=bool(compact_parent)||compact!=bool(compact_mtp)||(!compact&&(detached||consistency)))
        throw OrchardStateLookupError(Status::Invalid);
    EmptyBatchGuard guard(batch);
    if(const auto base=storage::ReadOrchardSnapshotBase(db);base&&context.height<=base->height)
        throw OrchardStateLookupError(Status::Invalid,"snapshot/reorg-floor");
    if(context.height==0 || context.height>INT32_MAX || parent.GetHash()!=context.parent_hash)
        throw OrchardStateError(OrchardStateErrorCode::Context);
    const auto parent_work=StoredHeaderWork(db,parent,context.height-1);
    const auto work=StoredHeaderWork(db,block.Header(),context.height);
    CheckStateMarkers(db,context.height,context.block_hash,block.Header().utreexo_root,consistency);
    if(RequiredLocal(db.getTip()).work!=work || work<=parent_work)
        throw OrchardStateLookupError(Status::Corruption);
    const auto current_state=RequiredLocal(db.getOrchardState());
    CheckCommitRecord(db,context,block.Header(),work,forest,current_state);
    const auto undo_parent=RequiredLocal(db.getOrchardUndoParent(current_state));
    if((context.height==context.activation_height)!=!undo_parent)
        throw OrchardStateLookupError(Status::Corruption);
    const auto retired=RequiredLocal(db.getLegacyRetirementState());
    if (retired.height!=context.height || retired.block_hash!=context.block_hash || retired.parent_hash!=context.parent_hash)
        throw OrchardStateLookupError(Status::Corruption);
    CheckFrozenLegacy(db,retired.record,context,context.height,context.block_hash);
    CheckRoot(block,StateRoot(db,context,retired.record,current_state,
        RequiredLocal(db.getOrchardCommitmentSets(current_state))),true);
    const auto reverse_sets=RequiredLocal(db.previewOrchardDisconnectCommitmentSets(current_state));
    if (undo_parent) {
        const auto parent_body=ReadStoredOrchardBlock(db,context.parent_hash,require_witness_commitment);
        CheckRoot(parent_body,StateRoot(db,ParentContext(context,parent),retired.record,*undo_parent,reverse_sets),true);
    }
    for(size_t i=0;i<block.Transactions().size();++i) {
        const auto location=RequiredLocal(db.getTxLocation(block.Transactions()[i].GetTxid().AsUint256()));
        if(location.first!=context.block_hash || location.second!=i)throw OrchardStateLookupError(Status::Corruption);
    }
    std::string encoded,error;UtreexoDelta delta;
    const auto status=db.getRaw(MakeUtreexoDeltaUndoKey(context.block_hash),encoded);
    if(status!=Status::Ok)throw OrchardStateLookupError(status==Status::NotFound?Status::Corruption:status);
    if(!DeserializeUtreexoDelta(encoded,delta,error))throw OrchardStateLookupError(Status::Corruption);
    std::optional<PreparedOrchardBlockCoins> forward_coins;
    auto restored=[&] {
        try {
            if constexpr(compact) {
                const auto before=UtreexoStump::deserialize(compact_parent->stump);
                const auto view=CaptureOrchardCatalogCoins(block,context,parent,*compact_parent,[&](const auto& id) {
                    return RequiredLocal(db.getOrchardCatalogNode(id));
                });
                if(detached) {
                    CheckValidatedOrchardParentImpl(db,context,block,parent,before.getCommitment(),view,
                        *compact_mtp,require_witness_commitment,*detached,true);
                    forward_coins.emplace(detached->Coins());
                } else {
                    // Synchronous component/reindex callers retain their full
                    // verifier. Production service callers require a seal.
                    // A block to undo may be from an older version.
                    forward_coins.emplace(PrepareOrchardBlockCoinsUnderChainstateLock(block,context,view,
                        *compact_mtp,require_witness_commitment,ShieldedFormatRule::Recorded));
                }
                const auto transition=PrepareCompactTransition(block,*forward_coins,parent,before);
                std::string rebuilt_delta,encoding_error;
                if(transition.After().serialize()!=forest.serialize()||
                    !SerializeUtreexoDelta(transition.Delta(),rebuilt_delta,encoding_error)||rebuilt_delta!=encoded)
                    throw OrchardStateLookupError(Status::Corruption);
                return before;
            } else return UndoOrchardForestDelta(forest,delta,parent,block.Header(),context.height);
        } catch(const OrchardForestError&){throw OrchardStateLookupError(Status::Corruption);}
    }();
    if(undo_parent)CheckCommitRecord(db,ParentContext(context,parent),parent,parent_work,restored,*undo_parent);
    auto changes=[&] {
        if constexpr(compact) {
            const auto undo=RequiredLocal(db.getUndo(context.block_hash));
            (void)CheckUndoBody(block,context.height,undo);
            UndoRecord rebuilt;
            std::vector<OrchardCoinChange> reverse;
            reverse.reserve(forward_coins->Changes().size());
            for(const auto& change:forward_coins->Changes()) {
                if(change.before) {
                    const auto& coin=*change.before;
                    rebuilt.spent.emplace_back(change.outpoint.txid.AsUint256(),change.outpoint.vout,
                        coin.value.GetUna(),coin.scriptPubKey,coin.isCoinbase,coin.height,
                        coin.is_confidential,coin.commitment);
                }
                if(change.after)rebuilt.created.emplace_back(change.outpoint.txid.AsUint256(),change.outpoint.vout);
                reverse.push_back({change.outpoint,change.after,change.before});
            }
            if(rebuilt.Serialize()!=undo.Serialize())throw OrchardStateLookupError(Status::Corruption);
            StorageCheck(db.stageOrchardDisconnect(token,current_state,batch));
            return reverse;
        } else return StageOrchardBlockCoinsAndStateDisconnectUnderChainstateLock(db,token,context,block,
            require_witness_commitment,batch);
    }();
    if constexpr(!compact)CheckUndoDeltaCoins(changes,delta,restored);
    // Coins/undo have now been checked against the exact body. Reconstruct
    // the filter independently, including inputs spent within this same block.
    // The encoded-data hash alone does not authenticate the stored element count.
    const auto undo=RequiredLocal(db.getUndo(context.block_hash));
    CheckStoredFilter(db,context,block,undo);
    for(const auto& tx:block.Transactions())StorageCheck(db.deleteTxIndex(token,tx.GetTxid().AsUint256(),&batch));
    StorageCheck(db.deleteHeightIndex(token,int(context.height),&batch));
    StorageCheck(db.deleteUtreexoCheckpointWithChecksum(token,int(context.height),&batch));
    StorageCheck(db.stageLegacyRetirementDisconnect(token,retired,batch,consistency));
    StageMarkers(db,token,parent,context.height-1,parent_work,batch,consistency);
    guard.Keep();
    if constexpr(compact)return StagedOrchardCompactDisconnect{std::move(*forward_coins),std::move(restored)};
    else return StagedOrchardDisconnect{std::move(changes),std::move(restored)};
}
StagedOrchardDisconnect StageOrchardChainstateDisconnectUnderLock(ChainDB& db,
    const ChainWriteToken& token,const OrchardBlockContext& context,const OrchardBlockCandidate& block,
    const BlockHeader& parent,const UtreexoForest& forest,bool witness,rocksdb::WriteBatch& batch) {
    return StageOrchardChainstateDisconnectImpl(db,token,context,block,parent,forest,witness,batch,nullptr,nullptr,nullptr);
}
StagedOrchardCompactDisconnect StageOrchardCompactChainstateDisconnectUnderLock(ChainDB& db,
    const ChainWriteToken& token,const OrchardBlockContext& context,const OrchardBlockCandidate& block,
    const BlockHeader& parent,const storage::catalog::State& current,const storage::catalog::State& previous,
    const OrchardBranchMtpLookup& mtp,bool witness,rocksdb::WriteBatch& batch,
    const ValidatedOrchardBlock* detached,const OrchardSelectedConsistency* consistency) {
    const auto before=UtreexoStump::deserialize(current.stump),after=UtreexoStump::deserialize(previous.stump);
    CheckOrchardCatalogStump(db,current,context,block.Header(),context.height,before);
    CheckOrchardCatalogStump(db,previous,context,parent,context.height-1,after);
    const auto undo=RequiredLocal(db.getUndo(context.block_hash)).Serialize();
    RequireOrchardCatalog(current.previous_record==storage::catalog::Hash(previous.Encode())&&
        current.undo==storage::catalog::Hash(std::string(undo.begin(),undo.end())));
    return StageOrchardChainstateDisconnectImpl(db,token,context,block,parent,before,witness,batch,&previous,&mtp,detached,consistency);
}

void AuditOrchardChainstateTipUnderLock(ChainDB& db,const ChainWriteToken& token,
    const OrchardBlockContext& context,const BlockHeader& parent,const UtreexoForest& forest,
    bool require_witness_commitment,bool require_catalog) {
    const auto block=ReadStoredOrchardBlock(db,context.block_hash,require_witness_commitment);
    rocksdb::WriteBatch abandoned;
    // Check reversibility without applying it. This also checks tip-local coins,
    // nullifier owners, anchor references, indexes and persistent undo/delta.
    const auto restored=StageOrchardChainstateDisconnectUnderLock(db,token,context,block,parent,forest,
        require_witness_commitment,abandoned);
    CheckOrchardCatalogUndo(db,context,block.Header(),parent,forest,restored.forest,
        RequiredLocal(db.getUndo(context.block_hash)).Serialize(),ReadOrchardCatalogRecord(db,context.block_hash),
        ReadOrchardCatalogRecord(db,context.parent_hash),require_catalog);
}
void AuditOrchardCompactStoredStepUnderLock(const ChainDB& db,const BlockStorage& files,
    const OrchardBlockCandidate& block,const ValidatedOrchardBlock& verified,
    const storage::catalog::State& previous,const storage::catalog::State& current){
    const auto bad=[]{throw OrchardStateLookupError(Status::Corruption,"selected-origin/stored-step");};
    const auto& c=verified.Context();const auto& parent=verified.ParentHeader();
    if(!verified.MatchesProfile()||!verified.MatchesWire(block)||block.Header().GetHash()!=c.block_hash||
        parent.GetHash()!=c.parent_hash||c.height<c.activation_height||
        previous.height+uint64_t{1}!=c.height||previous.block!=c.parent_hash||
        current.height!=c.height||current.block!=c.block_hash||current.parent!=c.parent_hash||
        RequiredLocal(db.getOrchardCatalogState(previous.block))!=previous.Encode()||
        RequiredLocal(db.getOrchardCatalogState(current.block))!=current.Encode())bad();
    const auto metadata=RequiredLocal(db.getHeaderMetadata(c.block_hash));
    if(metadata.height!=int(c.height)||metadata.parent_hash!=c.parent_hash||metadata.chainwork!=current.work||
        (metadata.status_flags&(BLOCK_HAVE_DATA|BLOCK_HAVE_UNDO))!=(BLOCK_HAVE_DATA|BLOCK_HAVE_UNDO)||
        (metadata.status_flags&(BLOCK_FAILED_VALID|BLOCK_FAILED_CHILD))||!metadata.data_size||!metadata.undo_size||
        StoredHeaderWork(db,block.Header(),c.height)!=current.work||StoredHeaderWork(db,parent,c.height-1)!=previous.work||
        RequiredLocal(db.getBlockHashByHeight(int(c.height)))!=c.block_hash)bad();
    const auto& wire=block.WireBytes();
    if(RequiredLocal(db.getBlockEncoding(c.block_hash))!=wire||
        RequiredLocal(files.readBlockBytes({metadata.file_number,metadata.data_pos,metadata.data_size}))!=
            std::string(wire.begin(),wire.end()))bad();
    const auto undo=RequiredLocal(db.getUndo(c.block_hash));
    if(undo.Serialize()!=BuildOrchardCoinUndo(verified.Coins()).Serialize()||
        RequiredLocal(files.readUndo({metadata.undo_file,metadata.undo_pos,metadata.undo_size}))!=undo.Serialize()||
        RequiredLocal(db.getOrchardUndoParent(verified.State().Next()))!=verified.State().Parent())bad();
    const auto before=UtreexoStump::deserialize(previous.stump),after=UtreexoStump::deserialize(current.stump);
    const auto transition=PrepareCompactTransition(block,verified.Coins(),parent,before);
    std::string delta,error,retained;const auto bytes=undo.Serialize();
    if(transition.After().serialize()!=after.serialize()||
        !SerializeUtreexoDelta(transition.Delta(),delta,error)||
        db.getRaw(MakeUtreexoDeltaUndoKey(c.block_hash),retained)!=Status::Ok||retained!=delta||
        current.previous_record!=storage::catalog::Hash(previous.Encode())||
        current.undo!=storage::catalog::Hash(std::string(bytes.begin(),bytes.end())))bad();
    CheckCommitRecord(db,c,block.Header(),current.work,after,verified.State().Next());
    if(verified.State().Parent())CheckCommitRecord(db,ParentContext(c,parent),parent,previous.work,before,*verified.State().Parent());
    CheckStoredFilter(db,c,block,undo);
    for(size_t i=0;i<block.Transactions().size();++i){
        const auto location=RequiredLocal(db.getTxLocation(block.Transactions()[i].GetTxid().AsUint256()));
        if(location.first!=c.block_hash||location.second!=i)bad();
    }
}
OrchardUndoCoverageStep AuditOrchardUndoStepUnderLock(
    const ChainDB& db,const BlockStorage& files,const OrchardBlockContext& context,
    const OrchardBlockCandidate& block,const BlockHeader& parent,
    const storage::OrchardStoredState& state,const UtreexoForest& forest,bool witness,bool require_catalog) {
    const auto corrupt=[] { throw OrchardStateLookupError(Status::Corruption); };
    std::string error;
    if(!context.activation_height || context.height<context.activation_height ||
        context.activation_height==UINT32_MAX || state.height!=context.height ||
        state.block_hash!=context.block_hash || block.Header().GetHash()!=context.block_hash ||
        block.Header().prev_block_hash!=context.parent_hash || parent.GetHash()!=context.parent_hash ||
        !block.Header().IsReservedValid() || !block.CheckSizeLimits(error) ||
        !block.CheckCoinbaseHeight(context.height,error) || !block.CheckIdentityCommitments(witness,error)) corrupt();
    const auto metadata=RequiredLocal(db.getHeaderMetadata(context.block_hash));
    if(metadata.height!=int(context.height) || metadata.parent_hash!=context.parent_hash ||
        (metadata.status_flags&(BLOCK_HAVE_DATA|BLOCK_HAVE_UNDO))!=(BLOCK_HAVE_DATA|BLOCK_HAVE_UNDO) ||
        (metadata.status_flags&(BLOCK_FAILED_VALID|BLOCK_FAILED_CHILD)) ||
        !metadata.data_size || !metadata.undo_size ||
        RequiredLocal(db.getBlockHashByHeight(int(context.height)))!=context.block_hash) corrupt();
    const auto raw=RequiredLocal(files.readBlockBytes({metadata.file_number,metadata.data_pos,metadata.data_size}));
    const auto& wire=block.WireBytes();
    if(raw!=std::string(wire.begin(),wire.end()) || RequiredLocal(db.getBlockEncoding(context.block_hash))!=wire) corrupt();
    const auto undo=RequiredLocal(db.getUndo(context.block_hash));
    if(RequiredLocal(files.readUndo({metadata.undo_file,metadata.undo_pos,metadata.undo_size}))!=undo.Serialize()) corrupt();
    const auto work=StoredHeaderWork(db,block.Header(),context.height);
    const auto parent_work=StoredHeaderWork(db,parent,context.height-1);
    if(work!=metadata.chainwork || work<=parent_work) corrupt();
    CheckCommitRecord(db,context,block.Header(),work,forest,state);
    auto parent_state=RequiredLocal(db.getOrchardUndoParent(state));
    if((context.height==context.activation_height)!=!parent_state) corrupt();
    if(parent_state && (parent_state->height+uint64_t{1}!=context.height ||
        parent_state->block_hash!=context.parent_hash)) corrupt();
    const auto model=CheckUndoBody(block,context.height,undo);
    std::vector<OrchardCoinChange> changes;
    changes.reserve(model.expected_created.size()+undo.spent.size());
    for(const auto& point:model.expected_created)changes.push_back({point,model.created.at(point),std::nullopt});
    for(const auto& coin:undo.spent)changes.push_back({OutPoint(TxId(coin.prev_txid),coin.prev_vout),std::nullopt,
        UTXOEntry(AmountUna::Una(coin.value),coin.scriptPubKey,coin.height,coin.is_coinbase)});
    std::string encoded;UtreexoDelta delta;
    StorageCheck(db.getRaw(MakeUtreexoDeltaUndoKey(context.block_hash),encoded));
    if(!DeserializeUtreexoDelta(encoded,delta,error)) corrupt();
    auto restored=[&] {
        try{return UndoOrchardForestDelta(forest,delta,parent,block.Header(),context.height);}
        catch(const OrchardForestError&){throw OrchardStateLookupError(Status::Corruption);}
    }();
    CheckUndoDeltaCoins(changes,delta,restored);
    CheckOrchardCatalogUndo(db,context,block.Header(),parent,forest,restored,undo.Serialize(),
        ReadOrchardCatalogRecord(db,context.block_hash),ReadOrchardCatalogRecord(db,context.parent_hash),require_catalog);
    if(parent_state)CheckCommitRecord(db,ParentContext(context,parent),parent,parent_work,restored,*parent_state);
    CheckStoredFilter(db,context,block,undo);
    for(size_t i=0;i<block.Transactions().size();++i) {
        const auto location=RequiredLocal(db.getTxLocation(block.Transactions()[i].GetTxid().AsUint256()));
        if(location.first!=context.block_hash || location.second!=i) corrupt();
    }
    return {std::move(parent_state),std::move(restored)};
}
} // namespace dinero::consensus
