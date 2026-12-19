#pragma once
#include "consensus/block_index.h"
#include "consensus/chainwork.h"
#include "consensus/header_chain.h"
#include "consensus/orchard_header.h"
#include "consensus/orchard_state_root.h"
#include "consensus/state_commitment.h"
#include "consensus/utreexo_maturity_leaf_activation.h"
#include "consensus/utreexo_stump.h"
#include "primitives/orchard_block_reader.h"
#include "crypto/sha256.h"
#include "storage/chain_db.h"
#include "storage/legacy_retirement.h"
#include "storage/orchard_catalog_state.h"
#include "storage/orchard_state.h"
#include <atomic>
#include <cstring>
#include <vector>

namespace dinero {
// The node's own stored state after a past selected block F, for proving an
// incoming branch from F instead of from the activation parent. Everything
// here comes from data the node committed when it validated F and the blocks
// above it; AuthenticateOrchardForkBaseline checks it against F's committed
// state root and utreexo root before any replay trusts it.
struct OrchardForkBaseline {
    uint32_t fork_height=0;
    uint256 fork_hash;
    arith_uint256 fork_work;
    storage::OrchardStoredState state;                   // after F
    std::vector<uint256> nullifiers;                     // raw order, after F
    std::vector<std::pair<uint256,uint64_t>> anchors;    // raw order, after F
    storage::catalog::State catalog;                     // after F
    storage::catalog::State parent_catalog;              // after F-1
    storage::LegacyRetirementRecord retirement;          // frozen at activation
    std::vector<BlockHeader> history;                    // genesis..F
    storage::OrchardStoredState live;                    // rolled back from
};

// Deepest disconnect (active tip minus fork height) proved from the fork. A
// deeper switch keeps the activation-parent path. Tests may override it;
// a negative value means "use the default".
inline constexpr uint32_t kMaxForkReorgDepth=1000;
inline std::atomic<int64_t> g_test_max_fork_reorg_depth{-1};
inline uint32_t MaxForkReorgDepth() {
    const auto value=g_test_max_fork_reorg_depth.load(std::memory_order_relaxed);
    return value<0?kMaxForkReorgDepth:uint32_t(value);
}

// Canonical logical encoding of ChainDB::readOrchardCommitmentSets (raw
// 32-byte order, domain tags, little-endian 64-bit counts).
inline storage::OrchardCommitmentSets ComputeOrchardCommitmentSets(
    const std::vector<uint256>& nullifiers,const std::vector<std::pair<uint256,uint64_t>>& anchors) {
    storage::OrchardCommitmentSets result;crypto::CSHA256 nf,anchor_hash;
    nf.Write(std::string("ONF1\x01",5));anchor_hash.Write(std::string("OAN1\x01",5));
    const auto number=[](crypto::CSHA256& hash,uint64_t n) {
        uint8_t bytes[8];for(unsigned i=0;i<8;++i)bytes[i]=uint8_t(n>>(8*i));hash.Write(bytes,8);};
    for(const auto& n:nullifiers){nf.Write(n.data,32);++result.nullifier_count;}
    number(nf,result.nullifier_count);nf.Finalize(result.nullifiers.data);
    for(const auto& [a,count]:anchors) {
        anchor_hash.Write(a.data,32);number(anchor_hash,count);
        ++result.anchor_count;result.anchor_references+=count;
    }
    number(anchor_hash,result.anchor_count);number(anchor_hash,result.anchor_references);
    anchor_hash.Finalize(result.anchors.data);
    return result;
}

// outgoing: selected blocks above F, tip first. Caller holds the selected
// owner so `fork` and `outgoing` are a consistent view of the block index;
// the storage reads themselves use one RocksDB snapshot.
// Value form for detached completion (no block-index pointers).
// History comes from `headers` when given (compact and snapshot-started
// nodes, like the snapshot replay), otherwise from stored headers.
inline StatusOr<OrchardForkBaseline> CaptureOrchardForkBaseline(
    const ChainDB& db,const std::vector<uint256>& outgoing,uint32_t fork_height,
    const uint256& fork_hash,const arith_uint256& fork_work,
    const consensus::HeaderChainSelector* headers=nullptr) {
    try {
        const auto read=db.readOrchardStateAtFork(outgoing,fork_hash);
        if(!read.ok())return read.status();
        if(read->at_fork.height!=fork_height)return Status::Corruption;
        OrchardForkBaseline b;
        b.fork_height=fork_height;b.fork_hash=fork_hash;b.fork_work=fork_work;b.live=read->live;
        b.state=read->at_fork;b.nullifiers=read->nullifiers;b.anchors=read->anchors;
        // Catalog states and nodes are immutable records keyed by hash.
        const auto catalog=db.getOrchardCatalogState(fork_hash);
        if(!catalog.ok())return catalog.status();
        b.catalog=storage::catalog::State::Decode(*catalog);
        const auto parent=db.getOrchardCatalogState(b.catalog.parent);
        if(!parent.ok())return parent.status();
        b.parent_catalog=storage::catalog::State::Decode(*parent);
        const auto retirement=db.getLegacyRetirementState();
        if(!retirement.ok())return retirement.status();
        b.retirement=retirement->record;
        b.history.resize(size_t(fork_height)+1);
        uint256 hash=fork_hash;
        for(size_t i=b.history.size();i-->0;) {
            if(headers) {
                const auto row=headers->GetHeaderValue(hash);
                if(!row || row->height!=i || row->header.GetHash()!=hash)return Status::NotFound;
                b.history[i]=row->header;hash=row->prev_hash;continue;
            }
            const auto header=db.getHeader(hash);
            if(!header.ok())return header.status();
            if(header->GetHash()!=hash)return Status::Corruption;
            b.history[i]=*header;hash=header->prev_block_hash;
        }
        if(!hash.IsNull())return Status::Corruption;
        return b;
    } catch(...) {return Status::Corruption;}
}
inline StatusOr<OrchardForkBaseline> CaptureOrchardForkBaseline(
    const ChainDB& db,const std::vector<const CBlockIndex*>& outgoing,const CBlockIndex& fork) {
    std::vector<uint256> hashes;hashes.reserve(outgoing.size());
    for(const auto* n:outgoing){if(!n)return Status::Invalid;hashes.push_back(n->hash);}
    try {return CaptureOrchardForkBaseline(db,hashes,fork.height,fork.hash,ChainworkFromHex(fork.chainwork));}
    catch(...) {return Status::Corruption;}
}
// Authentication of a captured baseline against F's own commitments, before
// any replay trusts it. `stage` names the first failed check.
struct OrchardForkAuthentication {
    Status status=Status::Corruption;
    const char* stage="unchecked";
};
inline OrchardForkAuthentication AuthenticateOrchardForkBaseline(
    const OrchardForkBaseline& b,const OrchardBlockCandidate& fork_body) {
    const auto refuse=[](const char* stage){return OrchardForkAuthentication{Status::Corruption,stage};};
    try {
        const auto& header=fork_body.Header();
        if(b.history.size()!=size_t(b.fork_height)+1 || header.GetHash()!=b.fork_hash ||
            b.history.back().GetHash()!=b.fork_hash || b.state.block_hash!=b.fork_hash ||
            b.state.height!=b.fork_height)return refuse("fork-identity");
        const auto context=consensus::SelectedOrchardBlockContext(header,b.fork_height);
        if(!context)return refuse("fork-context");
        const auto& c=b.catalog;c.Validate();b.parent_catalog.Validate();
        if(c.block!=b.fork_hash || c.height!=b.fork_height || c.parent!=header.prev_block_hash ||
            c.work!=b.fork_work || c.network!=context->domain.network_code ||
            c.branch!=context->domain.branch_id ||
            !std::equal(c.genesis.begin(),c.genesis.end(),context->domain.genesis_wire.begin()) ||
            c.activation!=context->activation_height ||
            c.leaf_activation!=consensus::GetUtreexoMaturityLeafActivationHeight() ||
            b.parent_catalog.block!=header.prev_block_hash ||
            uint64_t(b.parent_catalog.height)+1!=b.fork_height)return refuse("catalog-identity");
        const auto root=consensus::UtreexoStump::deserialize(c.stump).getCommitment();
        if(root.size()!=32 || !std::equal(root.begin(),root.end(),header.utreexo_root.begin()))
            return refuse("utreexo-root");
        const auto sets=ComputeOrchardCommitmentSets(b.nullifiers,b.anchors);
        if(sets.nullifier_count!=b.state.tree_size)return refuse("state-root");
        uint256 expected;
        try {
            // The root computation also refuses inconsistent sets/state.
            expected=consensus::ComputeOrchardSelectedStateRoot(
                {context->domain,context->activation_height,b.fork_height,context->parent_hash},
                b.retirement,b.state,sets,Params().orchard_catalog_commitment_activation_height,&b.parent_catalog);
        } catch(...) {return refuse("state-root");}
        const auto committed=consensus::FindStateCommitment(fork_body.Transactions().at(0).Historical(),
            consensus::StateCommitmentEncoding::Orchard);
        if(committed.status!=consensus::StateCommitmentStatus::Ok || committed.root!=expected)
            return refuse("state-root");
        return {Status::Ok,"ok"};
    } catch(...) {return refuse("exception");}
}
} // namespace dinero
