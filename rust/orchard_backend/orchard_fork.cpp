#include "orchard_transaction.h"
#include "consensus/dinero_shielded_profile.h"
#include <algorithm>

namespace dinero::orchard {
namespace {
void Require(bool ok) {
    if (!ok)
        throw BackendError(DINERO_ORCHARD_FORMAT);
}
// Keeps the backend's own status: a fault of this node must not look like a
// malformed value, because that is blamed on the block.
[[maybe_unused]] void Check(int32_t status) {
    if (status)
        throw BackendError(status);
}
Hash Copy(const uint8_t *data) {
    Hash h;
    std::copy_n(data, 32, h.begin());
    return h;
}
DineroOrchardFacts PublicFacts(const dinero_shielded_v2_effects &e, const std::vector<TransparentOutput> &outputs) {
    DineroOrchardFacts facts{};
    Require(e.native_count && e.native_count <= kMaxActionsV1 && e.exit_count <= kMaxActionsV1);
    facts.action_count = e.native_count;
    facts.flags = 3;
    const uint64_t payout = outputs.empty() ? 0 : outputs.front().amount_una;
    Require(outputs.size() <= 1 && payout <= kMaxMoneyUna && e.fee <= kMaxMoneyUna - payout);
    facts.value_balance = static_cast<int64_t>(payout + e.fee);
    std::copy_n(e.anchor, 32, facts.anchor);
    for (uint32_t i = 0; i < e.native_count; ++i) {
        std::copy_n(e.native_nullifiers[i], 32, facts.nullifiers[i]);
        std::copy_n(e.commitments[i], 32, facts.commitments[i]);
    }
    return facts;
}
struct Parts {
    std::span<const uint8_t> legacy, native;
    uint64_t exits;
};
Parts Split(std::span<const uint8_t> bytes) {
    Require(bytes.size() >= 20 && std::equal(bytes.begin(), bytes.begin() + 8, "DNFORK01"));
    uint32_t length = 0;
    uint64_t exits = 0;
    for (unsigned i = 0; i < 4; ++i)
        length |= uint32_t(bytes[8 + i]) << (8 * i);
    for (unsigned i = 0; i < 8; ++i)
        exits |= uint64_t(bytes[12 + i]) << (8 * i);
    Require(length >= 16 && length <= 1073 && bytes.size() >= 20 + length + 16 &&
            bytes.size() <= 20 + length + 1073);
    auto legacy = bytes.subspan(20, length);
    Require(std::equal(legacy.begin(), legacy.begin() + 8, "DNORFR01"));
    return {legacy, bytes.subspan(20 + length), exits};
}
}
// Unlike the other Dinero kinds a funding has a public balance, spends no note
// and carries the effect that its plan showed before proving.
DineroOrchardFacts FundingFacts(const dinero_shielded_v2_funding_facts &f) {
    DineroOrchardFacts facts{};
    const auto &e = f.effects;
    Require(e.native_count && e.native_count <= kMaxActionsV1 && !e.exit_count && f.value_balance < 0);
    facts.action_count = e.native_count;
    facts.flags = 2;
    facts.value_balance = f.value_balance;
    std::copy_n(e.anchor, 32, facts.anchor);
    std::copy_n(f.effect, 32, facts.effect);
    for (uint32_t i = 0; i < e.native_count; ++i) {
        std::copy_n(e.native_nullifiers[i], 32, facts.nullifiers[i]);
        std::copy_n(e.commitments[i], 32, facts.commitments[i]);
    }
    return facts;
}
TransactionEnvelope::TransactionEnvelope(std::shared_ptr<const dinero_shielded_v2_effects> effects,
                                         std::vector<TransparentOutput> outputs, std::span<const uint8_t> bytes)
    : native_(std::move(effects)), lock_time_(0), outputs_(std::move(outputs)), fee_(native_->fee),
      bundle_(nullptr, PublicFacts(*native_, outputs_)), bytes_(bytes.begin(), bytes.end()) {}
TransactionEnvelope::TransactionEnvelope(std::shared_ptr<const dinero_shielded_v2_funding_facts> facts,
                                         std::uint32_t lock_time, std::vector<EnvelopeInput> inputs,
                                         std::vector<TransparentOutput> outputs,
                                         std::vector<std::uint8_t> bundle_bytes, std::vector<std::uint8_t> bytes)
    : native_(facts, &facts->effects), lock_time_(lock_time), inputs_(std::move(inputs)),
      outputs_(std::move(outputs)), fee_(native_->fee), bundle_bytes_(std::move(bundle_bytes)),
      bundle_(nullptr, FundingFacts(*facts)), bytes_(std::move(bytes)) {}
Hash TransactionEnvelope::NativeDigest(SigningDomain domain, std::span<const PreviousOutput> coins, bool verify) const {
#ifdef DINERO_SHIELDED_POOL
    Require(consensus::DineroShieldedHeight(domain.network_code) != consensus::kDineroUnscheduled);
    Hash digest{};
    if (IsDineroFunding()) {
        const auto context = Context(domain, coins);
        std::vector<dinero_shielded_v2_coin> resolved;
        const auto funding = context.Funding(resolved);
        Check(dinero_shielded_v2_funding_authorize(bytes_.data(), bytes_.size(), &funding, verify, digest.data()));
        return digest;
    }
    Require(coins.empty());
    Check(dinero_shielded_v2_authorize(bytes_.data(), bytes_.size(), domain.network_code, domain.genesis_wire.data(),
                                       consensus::kDineroShieldedUpgrade, verify, digest.data()));
    return digest;
#else
    throw BackendError(DINERO_ORCHARD_FORMAT);
#endif
}
dinero_shielded_v2_funding_context SigningContext::Funding(std::vector<dinero_shielded_v2_coin> &coins) const {
    dinero_shielded_v2_funding_context context{};
    context.network = domain_.network_code;
    std::copy(domain_.genesis_wire.begin(), domain_.genesis_wire.end(), context.genesis);
    context.upgrade = consensus::kDineroShieldedUpgrade;
    context.fee = fee_;
    context.lock_time = lock_time_;
    coins.clear();
    for (const auto &in : inputs_) {
        // No funding can spend an output without a script. It has no address to
        // pass on either, which the backend would report as a fault of this node.
        Require(!in.script_pub_key.empty());
        auto &coin = coins.emplace_back();
        std::copy(in.txid_wire.begin(), in.txid_wire.end(), coin.txid);
        coin.vout = in.output_index;
        coin.sequence = in.sequence;
        coin.amount = in.amount_una;
        coin.script = in.script_pub_key.data();
        coin.script_len = in.script_pub_key.size();
    }
    context.coins = coins.data();
    context.coin_count = coins.size();
    Require(outputs_.size() <= 1);
    if (!outputs_.empty()) {
        const auto &change = outputs_.front();
        Require(!change.script_pub_key.empty() && change.script_pub_key.size() <= sizeof(context.change.script));
        context.change.amount = change.amount_una;
        context.change.len = static_cast<uint32_t>(change.script_pub_key.size());
        std::copy(change.script_pub_key.begin(), change.script_pub_key.end(), context.change.script);
    }
    return context;
}
std::vector<Hash> TransactionEnvelope::Nullifiers() const {
    std::vector<Hash> result;
    if (native_)
        for (uint32_t i = 0; i < native_->exit_count; ++i)
            result.push_back(Copy(native_->exit_nullifiers[i]));
    const auto &facts = UnverifiedFacts();
    for (uint32_t i = 0; i < facts.action_count; ++i)
        result.push_back(Copy(facts.nullifiers[i]));
    return result;
}
bool OrchardFrontier::IsNative() const noexcept {
    return bytes_.size() >= 8 && std::equal(bytes_.begin(), bytes_.begin() + 8, "DNFORK01");
}
OrchardFrontier OrchardFrontier::HistoricalTree() const {
    return IsNative() ? Decode(Split(bytes_).legacy) : *this;
}
OrchardFrontier OrchardFrontier::Native(std::span<const uint8_t> legacy, uint64_t exits,
                                        const dinero_shielded_v2_frontier &native) {
    const uint64_t limit = uint64_t{1} << 32;
    const auto historical = Decode(legacy);
    Require(!historical.IsNative() && exits <= limit - historical.Size() &&
            native.count <= limit - historical.Size() - exits);
    Require(native.len >= 16 && native.len <= sizeof(native.bytes));
    std::vector<uint8_t> bytes{'D', 'N', 'F', 'O', 'R', 'K', '0', '1'};
    for (unsigned i = 0; i < 4; ++i)
        bytes.push_back(uint8_t(legacy.size() >> (8 * i)));
    for (unsigned i = 0; i < 8; ++i)
        bytes.push_back(uint8_t(exits >> (8 * i)));
    bytes.insert(bytes.end(), legacy.begin(), legacy.end());
    bytes.insert(bytes.end(), native.bytes, native.bytes + native.len);
    return {Copy(native.index_root), historical.Size() + exits + native.count, std::move(bytes)};
}
OrchardFrontier OrchardFrontier::DecodeNative(std::span<const uint8_t> bytes) {
#ifdef DINERO_SHIELDED_POOL
    auto parts = Split(bytes);
    dinero_shielded_v2_frontier output{};
    Check(dinero_shielded_v2_append(parts.native.data(), parts.native.size(), nullptr, 0, &output));
    return Native(parts.legacy, parts.exits, output);
#else
    throw BackendError(DINERO_ORCHARD_FORMAT);
#endif
}
OrchardFrontier OrchardFrontier::AppendNative(std::span<const Hash> leaves, uint32_t exits) const {
#ifdef DINERO_SHIELDED_POOL
    Require(!leaves.empty() && leaves.size() <= 8 && exits <= 8);
    Parts p{bytes_, {}, 0};
    if (IsNative())
        p = Split(bytes_);
    dinero_shielded_v2_frontier output{};
    static_assert(sizeof(Hash) == 32);
    Check(dinero_shielded_v2_append(p.native.data(), p.native.size(), leaves[0].data(), leaves.size(), &output));
    return Native(p.legacy, p.exits + exits, output);
#else
    throw BackendError(DINERO_ORCHARD_FORMAT);
#endif
}
} // namespace dinero::orchard
