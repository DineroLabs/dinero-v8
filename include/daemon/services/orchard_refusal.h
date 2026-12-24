#pragma once

#include "daemon/services/orchard_refused_blocks.h"
#include "consensus/orchard_block_coins.h"
#include "consensus/orchard_candidate_coin_view.h"
#include "consensus/orchard_coin_snapshot.h"
#include "consensus/orchard_forest_transition.h"
#include "consensus/orchard_header.h"
#include "consensus/orchard_resources.h"
#include "consensus/orchard_state_error.h"
#include "consensus/orchard_transparent.h"
#include "orchard_backend.h"
#include "orchard_backend_ffi.h"
#include "primitives/orchard_block_reader.h"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace dinero {

// A verdict may blame a block only when everything that was judged is covered
// by its header. Besides the appended proof, that leaves out the witness of the
// coinbase, where every miner puts a nonce and a peer can put anything. The
// rules for the content never read it. It counts towards the size limits and
// towards whether a witness commitment is needed, so both are checked here: a
// copy that fails them proves nothing about the block.
inline bool ContentBoundToHeader(const OrchardBlockCandidate& block) {
    std::string error;
    return block.CheckSizeLimits(error) && block.CheckIdentityCommitments(true, error);
}

// An input that names an output its own block does not create. The coin capture
// reports it as a failed lookup, but it can be read off the block alone.
inline bool SpendsMissingOwnOutput(const OrchardBlockCandidate& block) {
    std::map<TxId, size_t> outputs;
    for (const auto& tx : block.Transactions())
        outputs.emplace(tx.GetTxid(), tx.IsOrchard() ? tx.Orchard().Outputs().size() : tx.Historical().vout.size());
    const auto missing = [&](const TxId& id, uint32_t index) {
        const auto own = outputs.find(id);
        return own != outputs.end() && index >= own->second;
    };
    for (const auto& tx : block.Transactions()) {
        if (tx.IsOrchard()) {
            for (const auto& input : tx.Orchard().Inputs()) {
                uint256 id;
                std::copy(input.txid_wire.begin(), input.txid_wire.end(), id.begin());
                if (missing(TxId(id), input.output_index)) return true;
            }
        } else if (!tx.Historical().IsCoinbase()) {
            for (const auto& input : tx.Historical().vin)
                if (missing(input.prevout.txid, input.prevout.vout)) return true;
        }
    }
    return false;
}

// Runs the part of the check that looks only at the block's own transactions
// and at coins that are already authenticated. There a malformed value is the
// block's fault; the same exception type elsewhere can mean damaged local data.
template <class Check>
auto OrchardContentStage(Check&& check) {
    try {
        return std::forward<Check>(check)();
    } catch (const std::invalid_argument&) {
        throw consensus::OrchardBlockCoinError(consensus::OrchardBlockCoinErrorCode::Body);
    }
}

// The lock rules answer a missing median time like a lock that has not expired
// yet. The first is a gap in this node's headers, the second the block's fault.
inline consensus::OrchardBranchMtpLookup RequireMedianTime(consensus::OrchardBranchMtpLookup lookup) {
    return [lookup = std::move(lookup)](uint32_t height) -> std::optional<uint64_t> {
        if (const auto time = lookup(height)) return time;
        throw std::runtime_error("median time of a parent block unavailable");
    };
}

// Unknown failures are Local: blaming a block needs a positive reason.
inline OrchardRefusal ClassifyOrchardRefusal(std::exception_ptr failure, const OrchardBlockCandidate& block) {
    using namespace consensus;
    const auto kind = [&]() -> OrchardRefusal {
        try {
            std::rethrow_exception(failure);
        } catch (const OrchardHeaderError& e) {
            // Too far in the future is true only for now.
            return e.Code() == OrchardHeaderErrorCode::Context || e.Code() == OrchardHeaderErrorCode::TimeTooNew
                ? OrchardRefusal::Local : OrchardRefusal::Invalid;
        } catch (const OrchardCandidateCoinError& e) {
            switch (e.Code()) {
                case OrchardCandidateCoinErrorCode::Proof:
                case OrchardCandidateCoinErrorCode::Metadata: return OrchardRefusal::DamagedCopy;
                case OrchardCandidateCoinErrorCode::DuplicateTransaction:
                case OrchardCandidateCoinErrorCode::HistoricalTransaction:
                case OrchardCandidateCoinErrorCode::DuplicateInput:
                case OrchardCandidateCoinErrorCode::InputOrder: return OrchardRefusal::Invalid;
                case OrchardCandidateCoinErrorCode::Context:
                case OrchardCandidateCoinErrorCode::OutputCollision: return OrchardRefusal::Local;
            }
        } catch (const OrchardForestError& e) {
            return e.Code() == OrchardForestErrorCode::Proof ? OrchardRefusal::DamagedCopy : OrchardRefusal::Local;
        } catch (const OrchardBlockCoinError& e) {
            return e.Code() == OrchardBlockCoinErrorCode::Context ? OrchardRefusal::Local : OrchardRefusal::Invalid;
        } catch (const OrchardResourceError&) {
            return OrchardRefusal::Invalid;
        } catch (const OrchardTransparentError& e) {
            return e.Code() == OrchardTransparentErrorCode::ContextMismatch ||
                    e.Code() == OrchardTransparentErrorCode::MissingMedianTime
                ? OrchardRefusal::Local : OrchardRefusal::Invalid;
        } catch (const OrchardStateError& e) {
            // BlockBody covers the compact accumulator transition. It runs only
            // after the coin capture verified the whole appended proof, so what
            // is left to disagree there is the root in the block's header.
            return e.Code() == OrchardStateErrorCode::Inactive || e.Code() == OrchardStateErrorCode::Context ||
                    e.Code() == OrchardStateErrorCode::ParentState
                ? OrchardRefusal::Local : OrchardRefusal::Invalid;
        } catch (const OrchardCoinLookupError& e) {
            // Only a complete coin view answers "not found" for an input.
            return e.SourceStatus() == Status::NotFound ? OrchardRefusal::Invalid : OrchardRefusal::Local;
        } catch (const orchard::BackendError& e) {
            return e.Status() == DINERO_ORCHARD_PANIC || e.Status() == DINERO_ORCHARD_NULL_ARGUMENT
                ? OrchardRefusal::Local : OrchardRefusal::Invalid;
        } catch (...) {
        }
        return OrchardRefusal::Local;
    }();
    try {
        const bool invalid = kind == OrchardRefusal::Invalid || SpendsMissingOwnOutput(block);
        if (!invalid) return kind;
        return ContentBoundToHeader(block) ? OrchardRefusal::Invalid : OrchardRefusal::DamagedCopy;
    } catch (...) {
        return OrchardRefusal::Local;
    }
}

} // namespace dinero
