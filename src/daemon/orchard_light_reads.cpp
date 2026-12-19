#include "daemon/orchard_light_reads.h"
#include "consensus/chainparams.h"
#include "consensus/orchard_state_root.h"
#include "consensus/state_commitment.h"
#include "crypto/sha256.h"
#include "daemon/runtime_block_reader.h"
#include "storage/chain_db.h"
#include "storage/orchard_catalog_state.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>

namespace dinero {
namespace {
uint256 DoubleSha(const uint256& left, const uint256& right) {
    uint8_t buf[64];
    std::memcpy(buf, left.data, 32);
    std::memcpy(buf + 32, right.data, 32);
    uint8_t mid[32];
    crypto::CSHA256().Write(buf, 64).Finalize(mid);
    uint256 out;
    crypto::CSHA256().Write(mid, 32).Finalize(out.data);
    return out;
}
bool Less(const uint256& a, const uint256& b) { return std::memcmp(a.data, b.data, 32) < 0; }
void Number(crypto::CSHA256& h, uint64_t n) {
    uint8_t b[8];
    for (int i = 0; i < 8; ++i) b[i] = uint8_t(n >> (8 * i));
    h.Write(b, 8);
}

std::atomic<uint64_t> g_undo_reads{0};

// Logical-set digests as of `height`, defined exactly as
// ChainDB::readOrchardCommitmentSets defines them for the selected view.
StatusOr<storage::OrchardCommitmentSets> CommitmentSetsAt(
    const ChainDB& db, const OrchardLightHistory& history, uint32_t height) {
    std::set<uint256, decltype(&Less)> above(&Less);
    for (auto it = history.ByHeight().upper_bound(height); it != history.ByHeight().end(); ++it)
        above.insert(it->second.block_hash);
    storage::OrchardCommitmentSets sets;
    crypto::CSHA256 nf_hash;
    nf_hash.Write(reinterpret_cast<const uint8_t*>("ONF1\x01"), 5);
    std::optional<uint256> previous;
    bool ordered = true;
    const auto status = db.forEachOrchardNullifier([&](const uint256& nf, const uint256& owner) {
        if (previous && !Less(*previous, nf)) { ordered = false; return false; }
        previous = nf;
        if (above.count(owner)) return true;
        nf_hash.Write(nf.data, 32);
        ++sets.nullifier_count;
        return true;
    });
    if (status != Status::Ok) return status;
    if (!ordered) return Status::Corruption;
    if (sets.nullifier_count != history.ByHeight().at(height).tree_size) return Status::Corruption;
    Number(nf_hash, sets.nullifier_count);
    nf_hash.Finalize(sets.nullifiers.data);

    std::map<uint256, uint64_t, decltype(&Less)> anchors(&Less);
    // The selected view includes references from before an imported snapshot.
    // Subtract only the suffix above the requested height. Repeated anchors
    // count once per block, including blocks with no Orchard transactions.
    const auto anchor_status = db.forEachOrchardAnchor([&](const uint256& anchor, uint64_t refs) {
        return anchors.emplace(anchor, refs).second;
    });
    if (anchor_status != Status::Ok) return anchor_status;
    for (auto it = history.ByHeight().upper_bound(height); it != history.ByHeight().end(); ++it) {
        const auto found = anchors.find(it->second.anchor);
        if (found == anchors.end() || !found->second) return Status::Corruption;
        if (--found->second == 0) anchors.erase(found);
    }
    crypto::CSHA256 anchor_hash;
    anchor_hash.Write(reinterpret_cast<const uint8_t*>("OAN1\x01"), 5);
    for (const auto& [anchor, count] : anchors) {
        anchor_hash.Write(anchor.data, 32);
        Number(anchor_hash, count);
        ++sets.anchor_count;
        sets.anchor_references += count;
    }
    Number(anchor_hash, sets.anchor_count);
    Number(anchor_hash, sets.anchor_references);
    anchor_hash.Finalize(sets.anchors.data);
    return sets;
}

std::vector<uint256> Txids(const OrchardBlockCandidate& block) {
    std::vector<uint256> ids;
    ids.reserve(block.Transactions().size());
    for (const auto& tx : block.Transactions()) ids.push_back(tx.GetTxid().AsUint256());
    return ids;
}

StatusOr<OrchardStatePoint> StatePointFrom(const ChainDB& db, const BlockStorage* storage,
    const OrchardLightHistory& history, const uint256& hash, uint32_t height) {
    const auto found = history.ByHeight().find(height);
    if (found == history.ByHeight().end()) return Status::NotFound;
    const auto& state = found->second;
    if (state.block_hash != hash) return Status::NotFound;
    auto body = ReadRuntimeBlockUnderLock(db, storage, hash, height);
    if (!body.ok()) return body.status();
    if (!body->IsOrchardProfile() || !body->Context()) return Status::Corruption;
    const auto& block = body->Orchard();
    const auto& context = *body->Context();
    if (context.height != height || context.activation_height != history.Activation()) return Status::Corruption;
    auto sets = CommitmentSetsAt(db, history, height);
    if (!sets.ok()) return sets.status();
    auto retirement = db.getLegacyRetirementState();
    if (!retirement.ok()) return retirement.status();

    const consensus::OrchardStateRootContext root_context{
        context.domain, context.activation_height, context.height, context.parent_hash};
    OrchardStatePoint point;
    try {
        const auto catalog_height = Params().orchard_catalog_commitment_activation_height;
        if (catalog_height != UINT32_MAX && height >= catalog_height) {
            auto parent = db.getOrchardCatalogState(context.parent_hash);
            if (!parent.ok()) return parent.status();
            point.preimage = consensus::BuildOrchardCatalogStateRootPreimage(root_context,
                retirement->record, state, *sets, storage::catalog::State::Decode(*parent));
        } else {
            point.preimage = consensus::BuildOrchardStateRootPreimage(
                root_context, retirement->record, state, *sets);
        }
    } catch (const std::exception&) {
        return Status::Corruption;
    }
    uint256 rebuilt;
    crypto::CSHA256().Write(point.preimage.data(), point.preimage.size()).Finalize(rebuilt.data);

    const auto& coinbase = block.Transactions().front().Historical();
    const auto committed = consensus::FindStateCommitment(coinbase, consensus::StateCommitmentEncoding::Orchard);
    if (committed.status != consensus::StateCommitmentStatus::Ok || committed.root != rebuilt)
        return Status::Corruption;   // never serve a rebuilt state the block does not commit to

    point.height = height;
    point.block_hash = hash;
    point.root = rebuilt;
    point.coinbase = block.Transactions().front().Serialize(TxSerializationMode::WithWitness);
    point.coinbase_branch = ComputeTransactionMerkleBranch(Txids(block), 0);
    return point;
}
} // namespace

std::vector<uint256> ComputeTransactionMerkleBranch(std::vector<uint256> layer, size_t index) {
    std::vector<uint256> branch;
    if (index >= layer.size()) return branch;
    while (layer.size() > 1) {
        const size_t sibling = (index ^ 1) < layer.size() ? (index ^ 1) : index;
        branch.push_back(layer[sibling]);
        std::vector<uint256> next;
        next.reserve((layer.size() + 1) / 2);
        for (size_t i = 0; i < layer.size(); i += 2)
            next.push_back(DoubleSha(layer[i], i + 1 < layer.size() ? layer[i + 1] : layer[i]));
        layer = std::move(next);
        index >>= 1;
    }
    return branch;
}

uint256 FoldTransactionMerkleBranch(uint256 node, size_t index, const std::vector<uint256>& branch) {
    for (const auto& sibling : branch) {
        node = (index & 1) ? DoubleSha(sibling, node) : DoubleSha(node, sibling);
        index >>= 1;
    }
    return node;
}

Status OrchardLightHistory::Refresh(const ChainDB& db, const storage::OrchardStoredState* floor) {
    auto tip = db.getOrchardState();
    if (!tip.ok()) return tip.status();
    const auto activation = Params().orchard_activation_height;
    const auto first = floor ? floor->height : activation;
    if (first < activation || first > tip->height) return Status::Corruption;
    if (activation_ != activation || from_snapshot_ != bool(floor) || (!by_height_.empty() &&
        (by_height_.begin()->first != first || (floor && by_height_.begin()->second != *floor))))
        by_height_.clear();
    activation_ = activation;
    from_snapshot_ = bool(floor);
    std::vector<storage::OrchardStoredState> fresh;   // newest first
    std::optional<storage::OrchardStoredState> state = *tip;
    while (state) {
        const auto held = by_height_.find(state->height);
        if (held != by_height_.end() && held->second == *state) break;   // already held from here down
        if (!fresh.empty() && state->height + 1 != fresh.back().height) return Status::Corruption;
        fresh.push_back(*state);
        if (floor && state->height == first) {
            if (*state != *floor) { by_height_.clear(); return Status::Corruption; }
            break;  // snapshot import deliberately creates no undo for the base
        }
        g_undo_reads.fetch_add(1, std::memory_order_relaxed);
        auto parent = db.getOrchardUndoParent(*state);
        if (!parent.ok()) { by_height_.clear(); return parent.status(); }
        if (*parent && (*parent)->block_hash.IsNull()) { by_height_.clear(); return Status::Corruption; }
        if (bool(*parent) != (state->height > first)) {
            by_height_.clear();
            return Status::Corruption;
        }
        state = *parent;
    }
    // Drop entries above the point where the walk met held history (reorg or
    // a tip that moved back), then add the newly walked blocks.
    const auto drop = fresh.empty() ? by_height_.upper_bound(tip->height)
                                    : by_height_.lower_bound(fresh.back().height);
    by_height_.erase(drop, by_height_.end());
    for (auto& s : fresh) by_height_.emplace(s.height, std::move(s));
    if (by_height_.empty() || by_height_.rbegin()->second != *tip ||
        by_height_.begin()->first != first ||
        by_height_.size() != size_t(tip->height - first) + 1) {
        by_height_.clear();
        return Status::Corruption;
    }
    return Status::Ok;
}

uint64_t OrchardLightUndoReads() noexcept { return g_undo_reads.load(); }

StatusOr<OrchardStatePoint> ReadOrchardStatePointUnderLock(
    const ChainDB& db, const BlockStorage* storage, OrchardLightHistory& history,
    const uint256& hash, uint32_t height, const storage::OrchardStoredState* floor) {
    if (floor && height < floor->height) return Status::Internal; // unavailable here, try an archive
    if (const auto status = history.Refresh(db, floor); status != Status::Ok) return status;
    return StatePointFrom(db, storage, history, hash, height);
}

StatusOr<OrchardRangePage> ReadOrchardRangePageUnderLock(
    const ChainDB& db, const BlockStorage* storage, OrchardLightHistory& history,
    const uint256& to_hash, uint32_t to_height,
    const OrchardRangeCursor& cursor, const OrchardRangeLimits& limits,
    const storage::OrchardStoredState* floor) {
    if (cursor.height > to_height || cursor.height < Params().orchard_activation_height) return Status::Invalid;
    if (floor && cursor.height < floor->height) return Status::Internal; // never drop a requested prefix
    if (const auto status = history.Refresh(db, floor); status != Status::Ok) return status;
    const auto to = history.ByHeight().find(to_height);
    const auto at = history.ByHeight().find(cursor.height);
    // Both blocks must be on the stored (active) Orchard chain.
    if (to == history.ByHeight().end() || to->second.block_hash != to_hash ||
        at == history.ByHeight().end() || at->second.block_hash != cursor.block_hash)
        return Status::NotFound;

    OrchardRangePage page;
    size_t bytes = 0;
    for (auto it = at; it != std::next(to); ++it) {
        const uint32_t height = it->first;
        // A snapshot does not include its parent's tree size. Inspect its
        // actual block instead of counting all pre-base actions as new ones.
        const bool has_previous = it != history.ByHeight().begin() || height == history.Activation();
        const auto previous_size = it == history.ByHeight().begin() ? 0 : std::prev(it)->second.tree_size;
        if (it->second.tree_size < previous_size) return Status::Corruption;
        if (has_previous && it->second.tree_size == previous_size) continue;
        auto body = ReadRuntimeBlockUnderLock(db, storage, it->second.block_hash, height);
        if (!body.ok()) return body.status();
        if (!body->IsOrchardProfile()) return Status::Corruption;
        const auto& block = body->Orchard();
        const auto ids = Txids(block);
        uint64_t actions = 0;
        const uint32_t first = height == cursor.height ? cursor.position : 0;
        for (uint32_t position = 0; position < block.Transactions().size(); ++position) {
            const auto& tx = block.Transactions()[position];
            if (!tx.IsOrchard()) continue;
            actions += tx.Orchard().UnverifiedFacts().action_count;
            if (position < first) continue;
            auto raw = tx.Serialize(TxSerializationMode::WithWitness);
            if (!page.transactions.empty() && bytes + raw.size() > limits.max_bytes) {
                page.next = OrchardRangeCursor{height, it->second.block_hash, position};
                return page;
            }
            bytes += raw.size();
            page.transactions.push_back({height, it->second.block_hash, position, std::move(raw),
                ComputeTransactionMerkleBranch(ids, position)});
        }
        if (actions > it->second.tree_size || (has_previous && actions != it->second.tree_size - previous_size))
            return Status::Corruption;
    }
    auto end = StatePointFrom(db, storage, history, to_hash, to_height);
    if (!end.ok()) return end.status();
    page.end = std::move(*end);
    return page;
}
} // namespace dinero
