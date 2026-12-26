#pragma once
namespace dinero::wallet::detail { class RuntimeReplayAuthorizationRetention; }
#include "consensus/orchard_transparent.h"
#include "consensus/dinero_shielded_profile.h"

namespace dinero::consensus {
class VerifiedOrchardAuthorizations;
[[nodiscard]] VerifiedOrchardAuthorizations VerifyOrchardAuthorizations(
    const OrchardCoinSnapshot& snapshot, orchard::SigningDomain domain,
    uint32_t candidate_height, const OrchardBranchMtpLookup& branch_mtp,
    ShieldedFormatRule rule = ShieldedFormatRule::Block);

// Both cryptographic authorization paths, balance, maturity and locks for one
// owned transaction/context. NOT full admission: anchor membership, nullifier
// freshness, pool state, activation and atomic application remain mandatory.
class VerifiedOrchardAuthorizations {
public:
    const VerifiedOrchardTransparentInputs& Transparent() const noexcept { return transparent_; }
    const orchard::VerifiedEnvelopeAuthorization& Orchard() const noexcept { return orchard_; }
    const orchard::TransactionEnvelope& Transaction() const noexcept {
        return transparent_.Snapshot().Transaction();
    }
private:
    // Exact process-local retention, only after a genuine verified capture.
    friend class dinero::wallet::detail::RuntimeReplayAuthorizationRetention;
    friend VerifiedOrchardAuthorizations VerifyOrchardAuthorizations(
        const OrchardCoinSnapshot&, orchard::SigningDomain, uint32_t,
        const OrchardBranchMtpLookup&, ShieldedFormatRule);
    VerifiedOrchardAuthorizations(VerifiedOrchardTransparentInputs transparent,
                                 orchard::VerifiedEnvelopeAuthorization orchard)
        : transparent_(std::move(transparent)), orchard_(std::move(orchard)) {}
    const VerifiedOrchardTransparentInputs transparent_;
    const orchard::VerifiedEnvelopeAuthorization orchard_;
};
} // namespace dinero::consensus
