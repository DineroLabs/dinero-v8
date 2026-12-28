#pragma once
#include "wallet/orchard_account_delivery.h"
#include "daemon/runtime_block_outbox.h"
#include "consensus/orchard_state_error.h"

namespace dinero {
namespace consensus {class ValidatedOrchardBlock;}
// A wallet file stands at a place that this node's record does not have.
class OtherRecordError final : public consensus::OrchardStateLookupError {
public:
    OtherRecordError() : OrchardStateLookupError(Status::Corruption) {}
    const char* what() const noexcept override {
        return "The private history of this wallet comes from another copy of the block chain. "
               "It is read again once this node is in sync and the wallet is unlocked";
    }
};
// Immutable branch views assembled by the selected service before wallet
// ownership. Revalidates Orchard authorizations/state from retained canonical
// replay material; does not independently certify historical consensus/baseline.
// Ordinary retained-only capture refuses missing pre-origin history/frames.
// A separate factory can prepend genuinely revalidated activation
// bodies without creating or renumbering any canonical delivery event.
class RuntimeAccountReplay {
public:
    // Each non-null handle owns its immutable value independently of this
    // view and of other records. Retain the handle while borrowing references
    // into its value. This allows bounded storage to release unrelated
    // records without invalidating a caller's active record.
    using EventHandle = std::shared_ptr<const RuntimeOutboxEvent>;
    using BlockHandle = std::shared_ptr<const OrchardBlockCandidate>;
    using StateHandle = std::shared_ptr<const consensus::PreparedOrchardState>;
    using AuthorizationHandle = std::shared_ptr<const std::vector<consensus::VerifiedOrchardAuthorizations>>;
    RuntimeOutboxCursor Head() const;
    // Profile facts are not a delivery event. In particular an authenticated
    // activation parent has no Event(1), body, authorization or applied cursor.
    struct ProfileFacts {orchard::SigningDomain domain;uint32_t activation_height;};
    ProfileFacts Profile() const;
    EventHandle Event(uint64_t sequence) const;
    wallet::OrchardAccountDelivery::RestorePoint Point(RuntimeOutboxCursor) const;
    // Whether this record has this place. A record keeps every change of the
    // chain its node went through, so the one of a new download, or of another
    // folder, differs even when the chain is the same. Point() refuses then.
    bool Holds(RuntimeOutboxCursor) const;
    // Immutable branch identity at a covered height; missing ancestry refuses.
    std::function<StatusOr<uint256>(uint32_t)> SelectedHashes(RuntimeOutboxCursor) const;
    uint32_t ForkHeight(RuntimeOutboxCursor,const uint256& block,uint32_t height) const;
    bool IsAncestorOf(RuntimeOutboxCursor,const uint256& block,uint32_t height) const;
    // The blocks above this one up to the tip at a place of the record, lowest
    // first, each as the event that first connected it. Nothing if that tip is
    // not above this block, or if a block between them is older than the pool.
    std::optional<std::vector<uint64_t>> BranchAbove(RuntimeOutboxCursor,const uint256& block,uint32_t height) const;
    BlockHandle Block(uint64_t sequence) const;
    StateHandle State(uint64_t sequence) const;
    AuthorizationHandle Authorizations(uint64_t sequence) const;
    // Every place in this record where a block with Dinero pool transactions was
    // connected or disconnected, in order. Sequence 0 is the revalidated prefix,
    // which holds one block per height. A wallet scan reads only these blocks.
    struct DineroBlock {uint64_t sequence;uint32_t height;bool connect;};
    std::span<const DineroBlock> DineroBlocks() const;
    BlockHandle Block(const DineroBlock&) const;
    // A separately revalidated pre-outbox prefix never manufactures local
    // delivery events. These observations are for uncertified recovery scans;
    // only Event/AdvanceDelivery may advance a canonical receipt.
    struct ActivationPrefixStep {
        consensus::OrchardBlockContext context;
        BlockHandle block;
        StateHandle state;
        AuthorizationHandle authorizations;
    };
    uint32_t ActivationPrefixHeight() const;
    wallet::OrchardAccountDelivery::RestorePoint ActivationOrigin() const;
    bool HoldsUnapplied(uint32_t height,const uint256&) const;
    wallet::OrchardAccountDelivery::RestorePoint UnappliedPrefixPoint(uint32_t,const uint256&) const;
    ActivationPrefixStep PrefixStep(uint32_t) const;
    // Factories. Restriction is by evidence, not caller identity: ReadSource
    // revalidates every page it captures, BuildWithActivationPrefix accepts
    // only steps carrying a revalidated block, and the activation-prefix base
    // comes from the captured material itself. Data stays opaque (defined in
    // the .cpp) and the constructor stays private, so no view exists without
    // that validation.
    using Source=std::function<RuntimeOutboxPage(RuntimeOutboxCursor,size_t)>;
    struct Data;
    static std::shared_ptr<Data> ReadSource(const Source&);
    static std::shared_ptr<const RuntimeAccountReplay> Build(std::shared_ptr<Data>);
    static std::shared_ptr<const RuntimeAccountReplay> EmptyActivationParent(
        const consensus::OrchardTransactionContext&);
    static std::optional<std::pair<uint32_t,uint256>> ActivationPrefixBase(const std::shared_ptr<Data>&);
    struct VerifiedPrefixStep {
        BlockHandle block;
        std::unique_ptr<const consensus::ValidatedOrchardBlock> checked;
    };
    static std::shared_ptr<const RuntimeAccountReplay> BuildWithActivationPrefix(
        std::shared_ptr<Data>,const std::function<VerifiedPrefixStep(uint32_t)>&);
    // Appends the source's events after this view's head and verifies ONLY
    // those, exactly as a full build would. Consumes the view: returns null
    // (view untouched) unless the caller held the only reference; any
    // continuity or validation failure throws and the material is discarded.
    static std::shared_ptr<const RuntimeAccountReplay> ExtendTail(
        std::shared_ptr<const RuntimeAccountReplay>&&,const Source&);
    // Would ExtendTail take this view now? It takes it only from its sole
    // owner, of the view AND of its data (restore points and prepared plans
    // hold the data without holding the view).
    static bool SoleOwner(const std::shared_ptr<const RuntimeAccountReplay>& view) {
        return view&&view.use_count()==1&&view->data_.use_count()==1;
    }
    // SQL statements the replay's private store has prepared so far.
    uint64_t SpoolStatementsPrepared() const;
    // Process-wide count of block nodes read from replay stores (tests).
    static uint64_t NodeReads() noexcept;
private:
    friend struct RuntimeAccountReplayTestAccess;
    static std::shared_ptr<const RuntimeAccountReplay> Capture(const Source&);
    static std::shared_ptr<const RuntimeAccountReplay> BuildTail(std::shared_ptr<Data>,uint64_t first=1);
    wallet::OrchardAccountDelivery::RestorePoint PointAt(const uint256&) const;
    explicit RuntimeAccountReplay(std::shared_ptr<const Data> data):data_(std::move(data)){}
    std::shared_ptr<const Data> data_;
};
} // namespace dinero
