#include "consensus/orchard_state_transition.h"
#include "consensus/dinero_shielded_profile.h"
#include <algorithm>
#include <limits>
#include <set>

namespace dinero::consensus {
namespace {
using Error = OrchardStateErrorCode;
[[noreturn]] void Fail(Error code) { throw OrchardStateError(code); }
uint256 WireHash(std::span<const uint8_t, 32> bytes) {
    uint256 hash; std::copy(bytes.begin(), bytes.end(), hash.begin()); return hash;
}
bool Lookup(const std::function<StatusOr<bool>(const uint256&)>& fn, const uint256& key) {
    if (!fn) throw OrchardStateLookupError(Status::Internal);
    const auto result = fn(key);
    if (!result.ok()) throw OrchardStateLookupError(result.status());
    return result.value();
}
uint256 EmptyRoot() { return WireHash(orchard::OrchardFrontier::Empty().Root()); }
// Draft eligibility: empty root or a root of the selected active parent
// history. Never accept roots produced earlier inside this block.
void CheckAnchor(const VerifiedOrchardAuthorizations& verified, const uint256& empty_root,
    const OrchardStateLookups& lookups, bool every_bundle) {
    const auto& facts = verified.Orchard().Orchard().Facts();
    constexpr uint8_t spends_enabled_flag = 0x01; // Orchard flag-byte bit 0.
    const auto anchor = WireHash(facts.anchor);
    // It spends no note, and its format allows only the empty Dinero root here.
    if (verified.Transaction().IsDineroFunding()) return;
    if ((every_bundle || (facts.flags & spends_enabled_flag)) && (verified.Transaction().IsDinero() || anchor != empty_root) &&
        !Lookup(lookups.active_anchor, anchor)) Fail(Error::Anchor);
}
} // namespace
uint32_t OrchardAnchorRuleHeight(uint8_t network_code) {
    switch (network_code) {
        case 0: return 180000;     // mainnet: owner-chosen; no earlier bundle has a non-empty, spends-disabled anchor
        case 1: return UINT32_MAX; // testnet: Orchard is not active there
        case 2: return 0;          // regtest: from Orchard activation
        default: Fail(Error::Context);
    }
}
void CheckOrchardAnchorPolicy(std::span<const VerifiedOrchardAuthorizations> transactions,
    const OrchardStateLookups& lookups) {
    const auto empty_root = EmptyRoot();
    for (const auto& verified : transactions) CheckAnchor(verified, empty_root, lookups, true);
}
CheckedOrchardTransactions CheckOrchardTransactions(const OrchardTransactionContext& context,
    const std::optional<storage::OrchardStoredState>& parent,
    std::span<const VerifiedOrchardAuthorizations> transactions, const OrchardStateLookups& lookups) {
    if (context.activation_height == UINT32_MAX || context.activation_height == 0 ||
        context.height < context.activation_height) Fail(Error::Inactive);
    if (context.height == 0 || context.height > uint32_t(std::numeric_limits<int32_t>::max()) ||
        context.parent_hash.IsNull()) Fail(Error::Context);
    // Validate even empty-block signing domains; no default implicit mainnet.
    (void)orchard::SigningContext::Create(context.domain, 0, {}, {}, 0);
    if (transactions.size() > storage::ORCHARD_STORED_BLOCK_NULLIFIER_LIMIT) Fail(Error::ResourceLimit);
    auto frontier = std::make_unique<orchard::OrchardFrontier>(orchard::OrchardFrontier::Empty());
    const auto empty_root = WireHash(frontier->Root());
    const bool every_bundle_anchor = context.height >= OrchardAnchorRuleHeight(context.domain.network_code);
    uint64_t balance = 0;
    if (context.height == context.activation_height) {
        if (parent) Fail(Error::ParentState);
    } else {
        if (!parent || parent->height != context.height - 1 || parent->block_hash != context.parent_hash ||
            parent->pool_balance > orchard::kMaxMoneyUna) Fail(Error::ParentState);
        try {
            frontier = std::make_unique<orchard::OrchardFrontier>(orchard::OrchardFrontier::Decode(
                {reinterpret_cast<const uint8_t*>(parent->frontier.data()), parent->frontier.size()}));
        } catch (const orchard::BackendError& e) {
            if (e.Status() == DINERO_ORCHARD_PANIC) throw;
            Fail(Error::ParentState);
        }
        if (frontier->Size() != parent->tree_size || WireHash(frontier->Root()) != parent->anchor)
            Fail(Error::ParentState);
        balance = parent->pool_balance;
    }
    std::vector<OrchardValueFlow> flows;
    std::vector<uint256> nullifiers;
    std::set<uint256> seen_nullifiers;
    std::set<orchard::Hash> seen_transactions;
    std::set<std::pair<orchard::Hash, uint32_t>> seen_inputs;
    uint64_t fees = 0;
    for (const auto& verified : transactions) {
        const auto& transparent = verified.Transparent();
        const auto& tx = verified.Transaction();
        if (tx.IsDinero()!=DineroShieldedActive(context.domain.network_code,context.height)) Fail(Error::Inactive);
        if (tx.IsDineroWithdrawal() && !DineroWithdrawalActive(context.domain.network_code,context.height)) Fail(Error::Inactive);
        if (transparent.CandidateHeight() != context.height ||
            transparent.Snapshot().ViewHeight() != context.height - 1 ||
            transparent.Snapshot().SigningDigest(context.domain) != transparent.OrchardIntent())
            Fail(Error::Context);
        if (!seen_transactions.insert(verified.Orchard().Txid()).second) Fail(Error::DuplicateTransaction);
        for (const auto& input : tx.Inputs())
            if (!seen_inputs.emplace(input.txid_wire, input.output_index).second) Fail(Error::DuplicateInput);
        const auto& facts = verified.Orchard().Orchard().Facts();
        if (facts.action_count == 0 || facts.action_count > orchard::kMaxActionsV1 ||
            facts.action_count + tx.ExitCount() > storage::ORCHARD_STORED_BLOCK_NULLIFIER_LIMIT - nullifiers.size())
            Fail(Error::ResourceLimit);
        CheckAnchor(verified, empty_root, lookups, every_bundle_anchor);
        std::vector<orchard::Hash> commitments;
        for (const auto& index : tx.Nullifiers()) {
            const auto nf = WireHash(index);
            if (!seen_nullifiers.insert(nf).second) Fail(Error::DuplicateNullifier);
            if (Lookup(lookups.spent_nullifier, nf)) Fail(Error::SpentNullifier);
            nullifiers.push_back(nf);
        }
        for (size_t i = 0; i < facts.action_count; ++i) {
            orchard::Hash cmx;
            std::copy(std::begin(facts.commitments[i]), std::end(facts.commitments[i]), cmx.begin());
            commitments.push_back(cmx);
        }
        const auto flow = GetOrchardValueFlow(transparent);
        const auto updated = ApplyOrchardValueFlows(balance, {flow});
        if (!updated.ok()) Fail(Error::PoolBalance);
        if (flow.fee > orchard::kMaxMoneyUna - fees) Fail(Error::ResourceLimit);
        fees += flow.fee;
        balance = updated.value(); flows.push_back(flow);
        frontier = std::make_unique<orchard::OrchardFrontier>(tx.IsDinero() ? frontier->AppendNative(commitments,tx.ExitCount()) : frontier->Append(commitments));
    }
    return CheckedOrchardTransactions(parent, balance, frontier->Size(), WireHash(frontier->Root()),
        std::string(frontier->Bytes().begin(), frontier->Bytes().end()),
        std::move(nullifiers), std::move(flows), fees);
}

PreparedOrchardState PrepareOrchardStateTransition(const OrchardBlockContext& context,
    const std::optional<storage::OrchardStoredState>& parent,
    std::span<const VerifiedOrchardAuthorizations> transactions, const OrchardStateLookups& lookups) {
    // A real block identity is required only by the block-state preparation
    // path. Transaction eligibility never fabricates one for its checks.
    if (context.activation_height == UINT32_MAX || context.activation_height == 0 ||
        context.height < context.activation_height) Fail(Error::Inactive);
    if (context.block_hash.IsNull() || context.block_hash == context.parent_hash)
        Fail(Error::Context);
    const auto checked = CheckOrchardTransactions(
        {context.height, context.parent_hash, context.activation_height, context.domain},
        parent, transactions, lookups);
    storage::OrchardStoredState next{context.height, context.block_hash, checked.Anchor(),
        checked.PoolBalance(), checked.TreeSize(), checked.Frontier()};
    return PreparedOrchardState(checked.Parent(), std::move(next), checked.Nullifiers(),
        checked.Flows(), checked.Fees());
}
} // namespace dinero::consensus
