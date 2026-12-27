#pragma once
#include <string>
#include "wallet/orchard_recovery_progress.h"
#include <memory>
#include <functional>
#include <stdexcept>
#include "wallet/orchard_account_state.h"
#include "wallet/orchard_account_catalog.h"
#include "wallet/orchard_proof_jobs.h"
#include "wallet/runtime_funding_candidates.h"
namespace dinero { class RuntimeOrdinaryDelivery; class RuntimeWalletRecovery; struct RuntimeOutboxCursor; class WalletManager; class RuntimeAccountReplay; struct WalletSigningIdentity; struct UnsignedTransaction; struct PendingPaymentIntent; struct SignResult; }
namespace dinero::wallet {
class AuthenticatedShieldInputs;
// Narrow request classification after authenticated catalog restoration.
// These observations do not authorize retries, replacement IDs, or release of
// reservations. Ownership/SQL/source failures remain separate generic errors.
class OrchardRequestError final : public std::runtime_error {
public:
    enum class Code { StaleAccountRevision, RequestIdConflict, RequestNotCurrent };
    explicit OrchardRequestError(Code code)
        : std::runtime_error("Orchard account delivery ownership or state mismatch"), code_(code) {}
    Code Reason() const noexcept { return code_; }
private:
    Code code_;
};
// An unsigned operation whose saved plan was made by the first Orchard
// builds. This build cannot rebuild that plan, so the operation can never be
// finished. It was cancelled when it was asked for: nothing was sent, what it
// had set aside is free, and the payment has to be made again.
class OrchardSavedPlanRetired final : public std::runtime_error {
public:
    OrchardSavedPlanRetired() : std::runtime_error(
        "This saved request was made by an older version and can no longer be finished. It has been cancelled; nothing was sent. Make the payment again.") {}
};
// A payment that the switch to the Dinero pool does not allow at this height:
// the old kind of private address stops working when the pool starts, the new
// kind starts then, and old private coins must be moved before they are spent.
class OrchardSwitchRefusal final : public std::runtime_error {
public:
    enum class Kind { OldAddress, NewAddress, OldCoins };
    OrchardSwitchRefusal(Kind kind,unsigned network,uint32_t start)
        : std::runtime_error(Text(kind,network,start)), kind_(kind) {}
    Kind Reason() const noexcept { return kind_; }
private:
    static std::string Text(Kind kind,unsigned network,uint32_t start) {
        const std::string prefix=network==0?"":network==1?"t":"r";
        const auto before=prefix+"dinorch1",after=prefix+"dinsh1";
        if(kind==Kind::OldCoins)return "This request spends old private coins, which have to be updated first (wallet.orchard.migrate). Updated private coins are sent with wallet.orchard.senddinero.";
        return kind==Kind::OldAddress
            ?"This is an old private address (it starts with "+before+"). It can no longer receive DIN. Ask for the new private address, which starts with "+after+"."
            :start==UINT32_MAX?"Private addresses that start with "+after+" are not in use on this network yet. Use the one that starts with "+before+"."
            :"New private addresses (they start with "+after+") work from block "+std::to_string(start)+". Until then, use the private address that starts with "+before+".";
    }
    Kind kind_;
};
// The list of payments that still wait for a block, or for blocks on top of
// theirs, is full. Nothing was reserved.
class OrchardTooManyPending final : public std::runtime_error {
public:
    OrchardTooManyPending() : std::runtime_error(
        "Too many payments of this account are still waiting to be confirmed. Try again after the next blocks.") {}
};
// A request that names an Orchard account this wallet does not have.
class OrchardAccountNotFound final : public std::runtime_error {
public:
    OrchardAccountNotFound() : std::runtime_error("No such Orchard account in this wallet") {}
};
// A cancel request for an operation that is not a Reserved entry of this account.
class OrchardOperationNotCancellable final : public std::runtime_error {
public:
    enum class Code { NotFound, Signed, NotSigned, Shield, MayHaveLeft, InMempool, Observed, Cancelled };
    explicit OrchardOperationNotCancellable(Code code)
        : std::runtime_error(Text(code)), code_(code) {}
    Code Reason() const noexcept { return code_; }
private:
    static const char* Text(Code code) noexcept {
        switch(code){
            case Code::Signed: return "The operation is already signed and cannot be cancelled";
            case Code::NotSigned: return "The operation is not signed yet; cancel it as a saved request";
            case Code::Shield: return "A signed shield cannot be cancelled";
            case Code::MayHaveLeft: return "The payment was handed to the network, or may have been; it cannot be cancelled";
            case Code::InMempool: return "The payment is waiting to be confirmed; it cannot be cancelled";
            case Code::Observed: return "The chain has already seen this payment; it cannot be cancelled";
            case Code::Cancelled: return "The operation was cancelled; it is not sent";
            default: return "No such Orchard operation in this account";
        }
    }
    Code code_;
};
// A spend whose fee cannot meet the mempool's minimum rate at its exact size.
// Thrown before anything is reserved, proved or stored: nothing to undo.
class OrchardFeeBelowMinimum final : public std::runtime_error {
public:
    OrchardFeeBelowMinimum(uint64_t required_fee_una,uint64_t virtual_size)
        : std::runtime_error("Network fee is below the minimum for this payment's size"),
          required_fee_una_(required_fee_una),virtual_size_(virtual_size) {}
    uint64_t RequiredFeeUna() const noexcept { return required_fee_una_; }
    uint64_t VirtualSize() const noexcept { return virtual_size_; }
private:
    uint64_t required_fee_una_,virtual_size_;
};
// A fee estimate found that the account cannot pay the amounts plus the fee
// they need, at any fee (OrchardAccountDelivery::EstimateSpendFee).
class OrchardInsufficientForFee final : public std::runtime_error {
public:
    OrchardInsufficientForFee():std::runtime_error("Insufficient Orchard funds for this payment and its fee"){}
};
// Throws OrchardFeeBelowMinimum, naming the smallest admissible fee, when
// fee/vsize is below min_fee_rate, with the mempool's comparison exactly.
// A rate of 0 checks nothing (no mempool).
void RequireOrchardFeeRate(uint64_t fee,uint64_t vsize,double min_fee_rate);
// The largest virtual size a shield spending these coins can have once it is
// signed. A taproot coin's signature has one size, so for those the bound is
// the exact size; a witness-v0 key-hash coin's signature varies by a few
// bytes and its largest size is used. No value when a coin is of a kind the
// shield signer does not sign: its size is then not known here.
std::optional<uint64_t> ShieldVirtualSizeBound(std::span<const orchard::ResolvedInput> inputs,
    std::span<const orchard::TransparentOutput> outputs,size_t payments,uint64_t fee);
// The same check for a shield whose coins are chosen and whose change address
// is not issued yet, so that a refusal uses up no address. Change, when there
// is any, goes to a taproot address: its size does not depend on which one.
void RequireShieldFeeRateBeforeChange(std::span<const orchard::ResolvedInput> inputs,bool has_change,
    size_t payments,uint64_t fee,double min_fee_rate);
// The mempool's virtual size of an Orchard transaction: weight is three times
// the txid preimage plus the canonical bytes (orchard_mempool_transaction.cpp).
uint64_t OrchardVirtualSize(const orchard::TransactionEnvelope&);
// An unforgeable, process-local capture of authenticated account bytes restored
// against one retained immutable replay. This carries no durable authority:
// the writer must authenticate the complete capture again in its transaction.
class OrchardCatalogCapture final {
public:
    ~OrchardCatalogCapture();
    OrchardCatalogCapture(const OrchardCatalogCapture&)=delete;
    OrchardCatalogCapture& operator=(const OrchardCatalogCapture&)=delete;
private:
    friend class OrchardAccountDelivery;
    struct Data;
    explicit OrchardCatalogCapture(std::unique_ptr<Data>);
    std::unique_ptr<Data> data_;
};
// A private recovery computation over one fully authenticated catalog capture.
// No lease, seed or SQLite connection survives preparation. Its encoded steps
// are consumed only by the bound writer after a fresh complete-capture check.
class OrchardCatalogRecoveryPlan final {
public:
    ~OrchardCatalogRecoveryPlan();
    OrchardCatalogRecoveryPlan(const OrchardCatalogRecoveryPlan&)=delete;
    OrchardCatalogRecoveryPlan& operator=(const OrchardCatalogRecoveryPlan&)=delete;
private:
    friend class OrchardAccountDelivery;
    struct Data;
    explicit OrchardCatalogRecoveryPlan(std::unique_ptr<Data>);
    std::unique_ptr<Data> data_;
};
// Process-local preparation for one exact Ready transition. It contains no
// wallet lease, seed, SQLite connection or replay callback. Preparation restores
// outside selected ownership; commit consumes it after rechecking the catalog.
class OrchardCatalogFinalizationPlan final {
public:
    ~OrchardCatalogFinalizationPlan();
    OrchardCatalogFinalizationPlan(const OrchardCatalogFinalizationPlan&)=delete;
    OrchardCatalogFinalizationPlan& operator=(const OrchardCatalogFinalizationPlan&)=delete;
private:
    friend class OrchardAccountDelivery;
    struct Data;
    explicit OrchardCatalogFinalizationPlan(std::unique_ptr<Data>);
    std::unique_ptr<Data> data_;
};
class OrchardAccount0RecoveryPlan final {
public:
    ~OrchardAccount0RecoveryPlan();
    OrchardAccount0RecoveryProgress Observation() const;
private:
    friend class OrchardAccountDelivery;
    struct Data;
    explicit OrchardAccount0RecoveryPlan(std::unique_ptr<Data>);
    std::unique_ptr<Data> data_;
};
// Owned plan returned after a checked reservation commit. The alias below
// retains the existing account API while allowing a source boundary to return
// this owner without exposing the entire account-delivery header.
struct OrchardPreparedSpend {
        uint64_t revision;
        orchard::Hash operation_id;
        OrchardOperationQueue committed_operations;
        orchard::WalletBundlePlan plan;
        orchard::SigningContext signing;
        std::vector<orchard::TransparentOutput> transparent_outputs;
        uint64_t fee_una;
    };
struct OrchardQueuedSpend {
        uint64_t revision;
        orchard::Hash operation_id;
        std::vector<orchard::TransparentOutput> transparent_outputs;
        uint64_t fee_una;
        bool enqueued = false;
        bool existing_request = false;
        bool archived = false;
        std::optional<OrchardOperationQueue::Entry> durable{};
        std::optional<OrchardAccountState::OperationObservation> observation{};
    };
// Prepared after durable Reserved, but not yet visible to the executor. The
// selected host releases its source owner before publishing. Dropping this
// ticket never cancels or releases its already committed reservation.
struct OrchardShieldRequest {
    std::unique_ptr<OrchardQueuedSpend> result;
    std::unique_ptr<OrchardProofJobs::Submission> submission;
    [[nodiscard]] std::unique_ptr<OrchardQueuedSpend> Publish() && noexcept {
        if(submission)result->enqueued=submission->Publish();
        return std::move(result);
    }
};
// A bound account consumer, not notification-provider readiness. Source events,
// prepared transitions and immutable restore lookups are acquired/validated
// before entering this owner. Lookups must never acquire chain locks or wait on
// a thread needing the wallet. Transparent baselines and account creation are separate duties.
class OrchardAccountDelivery {
public:
    struct Profile { orchard::SigningDomain domain; uint32_t activation, account; };
    // Ordinary payment with shared reservation ownership. This compatibility
    // entry prepares outside wallet ownership, then commits. The selected
    // service uses the private split below to prepare before its selected lock.
    // Every account must be caught up. Archived reactivation, both reservation
    // sets, signing and pending/history writes share one FULL writer transaction.
    // Unknown recovery catalogs refuse; COMMIT precedes signature publication.
    static SignResult SignAndStageOrdinaryForReplay(WalletManager&,
        const WalletSigningIdentity&,const RuntimeAccountReplay&,
        const UnsignedTransaction&,const PendingPaymentIntent&);
    struct RestorePoint {
        storage::OrchardStoredState checkpoint;
        OrchardWalletRestoreLookups lookups;
    };
    struct Applied { uint64_t revision; OrchardAccountState account; };
    // Requires an existing encrypted account under the real database identity.
    // No cursor setter, implicit enrollment or rescan reset is exposed here.
    static Applied Read(WalletManager&, uint64_t session, const Profile&, const RestorePoint&);
    // Authenticated metadata chooses a cursor only inside this owner; full
    // account restoration against its immutable branch view must then succeed.
    // No metadata-only spendable account or unauthenticated cursor is exposed.
    static Applied ReadForReplay(WalletManager&,uint64_t session,const Profile&,const RuntimeAccountReplay&);
    struct IssuedReceiver { uint64_t revision; std::string address; uint32_t index; };
    // Existing authenticated account only. Capture replay material before
    // wallet ownership. The FULL transaction retains the previous envelope
    // and advances just its issuance counter before returning the address.
    // Never creates identity/schema/account or resets scan/pending state.
    // An authenticated captured prefix is not current-chain spend readiness.
    static IssuedReceiver IssueReceiverForReplay(WalletManager&,uint64_t session,
        const Profile&,const RuntimeAccountReplay&,orchard::WalletScope);

    // Generated or explicitly preactivation-enrolled catalog only: fully restore current and
    // retained owners before the writer, then recheck and allocate a never-used
    // number and its encrypted origin
    // snapshot in one FULL transaction. Returns its first external receiver.
    // Origin is actual immutable activation-parent state, not caught-up progress.
    // Uncertified recovery, missing declared accounts, and foreign rows refuse.
    // Both catalog writers require a released caller wallet lease and SQL transaction.
    static IssuedReceiver CreateAccountForReplay(WalletManager&,uint64_t session,
        const Profile&,const RuntimeAccountReplay&);

    // Actual receiving RPC boundary: capture and restore the complete known
    // catalog outside wallet/seed/SQL owners, then recheck its exact bytes before
    // advancing the requested counter in a FULL transaction. Unknown inventory refuses.
    // This does not assert chain catch-up or change the narrow legacy read API.
    static IssuedReceiver IssueCatalogReceiverForReplay(WalletManager&,uint64_t session,
        const Profile&,const RuntimeAccountReplay&,orchard::WalletScope);

    // Whether a signed operation's transaction may have left this node. Kept
    // in its own table, outside every sealed Orchard snapshot, so a binary
    // that predates it opens the wallet unchanged and ignores it.
    //
    // A row is written in the transaction that makes an operation signed:
    // signed here, handed to nothing. RecordSubmissionAttempt is committed
    // BEFORE the transaction is handed to the mempool (which relays at once),
    // and RecordSubmissionOutcome after. A crash in between leaves an attempt
    // counted, which reads as "may have left". An admission is never undone.
    // Attempts in flight are counted, so overlapping calls cannot clear each
    // other. Needs neither the seed nor an unlocked wallet.
    //
    // Unknown never reads as safe: an operation with no row (signed by an
    // earlier binary) may have left, and its first attempt records it as sent.
    static void RecordSubmissionAttempt(WalletManager&,uint64_t session,const orchard::Hash& operation);
    static void RecordSubmissionOutcome(WalletManager&,uint64_t session,const orchard::Hash& operation,bool may_have_left);
    [[nodiscard]] static bool SubmissionMayHaveLeft(WalletManager&,uint64_t session,const orchard::Hash& operation);
    // Operations that no block can take any more: from before the switch to the
    // Dinero pool, or because another transaction took a coin or a note.
    // They no longer hold coins or notes; this list is all that is left of them.
    struct ExpiredOperation { orchard::Hash id{}; bool shield=false; std::string txid; };
    [[nodiscard]] static std::vector<ExpiredOperation> ReadExpired(WalletManager&,uint64_t session,uint32_t account);

    // Remove one SIGNED spend whose transaction is known not to have left
    // this node, and release its notes. Refuses with
    // OrchardOperationNotCancellable unless all hold: the entry is a signed
    // spend (not a shield); the account has no chain observation of it; the
    // submission record says it was signed here, never admitted, and has no
    // attempt in flight; and in_mempool, called with the signed bytes before
    // the write and with no wallet owner held, says it is not waiting there.
    // The removal and a "cancelled" mark in the submission record commit
    // together; RecordSubmissionAttempt refuses a cancelled operation, so a
    // finish that read the entry earlier cannot send it afterwards.
    // What this cannot know: whether a copy of this wallet elsewhere sent it.
    // The caller must say so to the user.
    static uint64_t CancelSignedSpendForReplay(WalletManager&,uint64_t session,
        const Profile&,const RuntimeAccountReplay&,const orchard::Hash& operation_id,
        const std::function<bool(const std::vector<uint8_t>& transaction)>& in_mempool);
    // The waiting deposits (account, operation) that spend a coin of one of
    // these transactions (IDs as text). None while the wallet is locked.
    [[nodiscard]] static std::vector<std::pair<uint32_t,orchard::Hash>> ReadDepositsSpending(
        WalletManager&,uint64_t session,const std::set<std::string>& lost);
    // Remove one of them, whatever its phase, and release its other coins. The
    // caller knows that no block can take those transactions any more, so none
    // can take the deposit, wherever it was sent. It is listed as expired.
    static uint64_t ReleaseLostDepositForReplay(WalletManager&,uint64_t session,
        const Profile&,const RuntimeAccountReplay&,const orchard::Hash& operation_id,const std::set<std::string>& lost);
private:
    static uint64_t CancelOperationForReplay(WalletManager&,uint64_t session,
        const Profile&,const RuntimeAccountReplay&,const orchard::Hash& operation_id,OrchardProofJobs*,
        const std::function<bool(const std::vector<uint8_t>&)>* signed_in_mempool,
        const std::set<std::string>* lost=nullptr);
public:

    // Text form of an existing account's full viewing key, for an auditor.
    // Whoever holds it sees every payment the account received and made, and
    // cannot spend. Needs the unlocked wallet (the key is derived from its
    // seed and is not stored). Reads only: no account, address or state is
    // written. An account the wallet does not have refuses with
    // OrchardAccountNotFound.
    static std::string ExportViewingKeyText(WalletManager&,uint64_t session,uint32_t account);

    // Remove one Reserved (not yet signed) operation and release what it held:
    // its notes, or a shield's transparent inputs, live only in that entry.
    // Same capture/recheck/FULL-transaction discipline as issuance. A signed
    // (Ready) or unknown operation refuses with OrchardOperationNotCancellable
    // and nothing changes. After COMMIT, the in-memory proof job for this ID,
    // if any, is cancelled or its unused result discarded; a running proof
    // finishes and is discarded. Returns the new account revision.
    static uint64_t CancelReservedForReplay(WalletManager&,uint64_t session,
        const Profile&,const RuntimeAccountReplay&,const orchard::Hash& operation_id,OrchardProofJobs*);

    // A pure Orchard-input spend. The randomized plan escapes only after its
    // nullifiers and any internal change receiver are retained and committed.
    // Caller must prove outside the wallet lease, persist Ready through the
    // bound owner below, then perform fresh selected-chain admission. No relay
    // or readiness claim is made by this captured-source transaction.
    using PreparedSpend = OrchardPreparedSpend;
    static PreparedSpend ReserveCatalogSpendForReplay(WalletManager&,uint64_t session,
        const Profile&,uint64_t expected_revision,const RuntimeAccountReplay&,
        const orchard::Hash& operation_id,std::span<const orchard::WalletPayment>,
        std::span<const orchard::TransparentOutput>,uint64_t fee_una);
    // Transparent-input shielding reservation component. The selected source
    // owner must authenticate exact unspent coins/maturity and retain its head
    // while calling. This owner checks durable wallet coins and BOTH ordinary
    // and reconciled Orchard reservations before a randomized plan may escape.
    // Commit precedes return; caller proves/signs only afterward. No request
    // retry, service/RPC host, transparent signature or admission is implied.
    static std::unique_ptr<PreparedSpend> ReserveCatalogShieldForReplay(WalletManager&,uint64_t session,
        const Profile&,uint64_t expected_revision,const RuntimeAccountReplay&,
        const orchard::Hash& operation_id,std::span<const orchard::ResolvedInput>,
        std::span<const orchard::WalletPayment>,std::span<const orchard::TransparentOutput>,
        uint64_t fee_una);
    using QueuedSpend = OrchardQueuedSpend;
    // Exact ordered input/recipient/memo/change/fee request binding. Reserve
    // under the caller's selected source owner, claim executor capacity before
    // committing, and publish work only after COMMIT. Matching current/archive
    // retries return retained state without generating or re-enqueueing a plan.
    static std::unique_ptr<QueuedSpend> QueueCatalogShieldRequestForReplay(
        WalletManager&,uint64_t session,const Profile&,uint64_t expected_revision,
        const RuntimeAccountReplay&,const orchard::Hash&,std::span<const orchard::ResolvedInput>,
        std::span<const orchard::WalletPayment>,std::span<const orchard::TransparentOutput>,
        uint64_t fee_una,OrchardProofJobs&);
    // Selected service staging: commits Reserved and returns an unpublished
    // executor ticket. The source owner must be released before Publish().
    static OrchardShieldRequest PrepareCatalogShieldRequestForReplay(
        WalletManager&,uint64_t session,const Profile&,uint64_t expected_revision,
        const RuntimeAccountReplay&,const orchard::Hash&,std::span<const orchard::ResolvedInput>,
        std::span<const orchard::WalletPayment>,std::span<const orchard::TransparentOutput>,
        uint64_t fee_una,OrchardProofJobs&);
    // Read-only authenticated retry lookup. Missing is explicit null; errors
    // throw. Never prepares a plan or consults executor/coin availability.
    // Authenticate intent before automatic selection. A match returns its
    // exact retained inputs/change; older unknown details refuse, never infer.
    // Candidate capture is read-only and requires every enrolled account at
    // the captured source head. Selected coin validation remains with service.
    static std::vector<orchard::ResolvedInput> ReadCatalogShieldCandidatesForReplay(
        WalletManager&,uint64_t session,const Profile&,uint64_t expected_revision,
        const RuntimeAccountReplay&);
    static std::unique_ptr<QueuedSpend> FindStoredShieldRequestForReplay(
        WalletManager&,uint64_t session,const Profile&,const RuntimeAccountReplay&,
        const orchard::Hash&,std::span<const orchard::WalletPayment>,uint64_t fee);
    static std::unique_ptr<QueuedSpend> FindCatalogShieldRequestForReplay(
        WalletManager&,uint64_t session,const Profile&,const RuntimeAccountReplay&,
        const orchard::Hash&,std::span<const orchard::ResolvedInput>,
        std::span<const orchard::WalletPayment>,std::span<const orchard::TransparentOutput>,uint64_t fee_una);
    // Service lifetime must outlive this call. Capacity/task/context/result
    // allocation happens before Reserved commits. Returns a preallocated owner;
    // stopped executor is explicit enqueued=false, never a cancellation permit.
    static std::unique_ptr<QueuedSpend> QueueCatalogSpendForReplay(
        WalletManager&,uint64_t session,const Profile&,uint64_t expected_revision,
        const RuntimeAccountReplay&,const orchard::Hash&,
        std::span<const orchard::WalletPayment>,std::span<const orchard::TransparentOutput>,
        uint64_t fee_una,OrchardProofJobs&);
    // Request ID is bound to the exact ordered recipients/memos/outputs/fee
    // and authenticated wallet/domain/account. Matching retries return saved
    // current/archive bytes without preparing or publishing another proof.
    // Legacy unknown bindings and changed request contents refuse. Revision
    // precondition applies to new work; a retry may carry its original revision.
    // enqueued means THIS call published a task, not durable delivery/readiness.
    static std::unique_ptr<QueuedSpend> QueueCatalogRequestForReplay(
        WalletManager&,uint64_t session,const Profile&,uint64_t expected_revision,
        const RuntimeAccountReplay&,const orchard::Hash& request_id,
        std::span<const orchard::WalletPayment>,std::span<const orchard::TransparentOutput>,
        uint64_t fee_una,OrchardProofJobs&,
        // >0: refuse, before reserving, a fee below this rate (una per vbyte,
        // compared exactly as mempool admission does) at the spend's exact size.
        double min_fee_rate=0.0);
    struct OwnedProof {
        uint64_t revision;
        std::optional<OrchardProofJobs::State> state;
        std::unique_ptr<orchard::ProvedWalletBundle> proof;
    };
    // Fully authenticate all declared/reached owners in the caller-captured
    // source before inspecting a proof job. Pin persistent wallet identity,
    // manager instance, live session, network/branch and account. Copy only;
    // checked read COMMIT precedes return. Missing job never authorizes retry,
    // cancellation, regeneration or release of a durable reservation.
    // Full catalog restoration releases wallet, seed and SQLite ownership.
    // Borrowed caller leases/transactions refuse. A complete owned recheck and
    // checked read COMMIT precede return of a proof copy; jobs remain retained.
    static OwnedProof ReadCatalogProofForReplay(WalletManager&,uint64_t session,
        const Profile&,const RuntimeAccountReplay&,const orchard::Hash&,OrchardProofJobs&);
    struct RequestProof {
        uint64_t revision;
        OrchardOperationQueue::Entry durable;
        std::optional<OrchardProofJobs::State> state;
        std::unique_ptr<orchard::ProvedWalletBundle> proof;
    };
    // Default is read-only. Explicit completion may opt into resuming a missing
    // process-local job from a sealed original plan, after current catalog,
    // receipt, observation and intent checks. No new payment construction.
    // Publication follows checked COMMIT with wallet/seed ownership released.
    // Require an existing current request with
    // the exact ordered recipients/memos/outputs/fee before looking up its job.
    // Authenticate the complete catalog and pin the actual wallet/session.
    // Unknown/archived IDs and missing legacy capsules cannot recreate work.
    static RequestProof ReadCatalogRequestProofForReplay(WalletManager&,uint64_t session,
        const Profile&,const RuntimeAccountReplay&,const orchard::Hash&,
        std::span<const orchard::WalletPayment>,std::span<const orchard::TransparentOutput>,
        uint64_t fee_una,OrchardProofJobs&,bool resume_missing=false);
    // Completion by ID requires the complete request already sealed in this
    // current account. Full catalog restoration authenticates its identity-bound
    // digest before executor lookup. Unknown, archived, legacy-without-details,
    // and wrong-kind requests refuse without creating or replacing work.
    static RequestProof ReadStoredCatalogRequestProofForReplay(WalletManager&,uint64_t session,
        const Profile&,const RuntimeAccountReplay&,const orchard::Hash&,
        bool shield,OrchardProofJobs&,bool resume_missing=false);
    // Same explicit resume opt-in for the complete authenticated shield request.
    // Archived IDs refuse; resumption never releases reservations.
    static RequestProof ReadCatalogShieldRequestProofForReplay(
        WalletManager&,uint64_t session,const Profile&,const RuntimeAccountReplay&,
        const orchard::Hash&,std::span<const orchard::ResolvedInput>,
        std::span<const orchard::WalletPayment>,std::span<const orchard::TransparentOutput>,
        uint64_t fee_una,OrchardProofJobs&,bool resume_missing=false);
    // Exact existing reservation and authorization only. Signed bytes must not
    // leave the host for admission/relay until this checked commit returns.
    // Ready retries preserve identical bytes; no cancellation/release API is
    // exposed here because proof exposure cannot be inferred from absence.
    static Applied ReadyCatalogSpendForReplay(WalletManager&,uint64_t session,
        const Profile&,uint64_t expected_revision,const RuntimeAccountReplay&,
        const orchard::Hash&,const consensus::VerifiedOrchardAuthorizations&);

    struct FinalizedProof {
        Applied state;
        bool retired_job;
    };
    // Authenticate the current catalog and exact owned completed job, retain
    // its verified signed envelope as Ready, then retire only that captured
    // executor job after checked COMMIT. No proof bytes escape on failure.
    // Exact Ready retry may succeed without a job; it performs no new proof,
    // selection or reservation. Retirement is optional cleanup, not admission.
    // Caller verifies authorizations outside wallet ownership and still needs
    // fresh selected-chain admission before relay.
    static FinalizedProof FinalizeCatalogProofForReplay(WalletManager&,uint64_t session,
        const Profile&,const RuntimeAccountReplay&,const orchard::Hash&,
        const consensus::VerifiedOrchardAuthorizations&,OrchardProofJobs&);

    // A confirmed payment that ArchiveFinished took off the list of waiting ones.
    struct FinishedOperation {
        orchard::Hash id;
        OrchardAccountState::OperationObservation observation;
        bool shield_request,spend_request;
        std::optional<unsigned> saved_plan_version;
    };
    struct Enrolled {
        uint32_t number; Applied state;
        // Reached, authenticated archive identities/revisions in head order.
        // Recovery compares these again before effects and final completion.
        std::vector<std::pair<orchard::Hash,uint64_t>> archive_revisions;
        std::vector<FinishedOperation> finished; // The same records, in the same order.
    };
    // Discover current rows, then authenticate and fully restore every account
    // in one SQLite snapshot under key ownership. Row locators are not an
    // authenticated catalog: this does not detect prior deletion or certify
    // account completeness. A zero receipt must fully restore at the exact
    // source origin; recovery scans every event to enroll it. Only archive rows reached from authenticated
    // account heads may use derived identities; unrelated rows still refuse.
    static std::vector<Enrolled> ReadEnrolledForReplay(
        WalletManager&,uint64_t session,const RuntimeAccountReplay&);
    // Both snapshots authenticated under the same wallet instance and identity,
    // but their catalog content changed while restoration released ownership.
    // Callers may recapture source and catalog; corruption/session errors retain
    // their original failure and are never classified as this retryable result.
    class CatalogChanged final : public std::runtime_error {
    public:
        CatalogChanged():std::runtime_error("Authenticated Orchard catalog changed during read"){}
    };
    struct CatalogEnrolled {
        OrchardAccountCatalog::Snapshot catalog;
        std::vector<Enrolled> accounts;
    };
    // What a spend or unshield of this intent would cost, without reserving
    // or changing anything. It runs the SAME note selection and sizing as the
    // queue path (one function, SizeSpendForIntent in the .cpp) and repeats
    // it until the fee covers the size that fee itself produces: a higher fee
    // can take one more note, or add or drop the change output, and that
    // changes the action count. The figure is advice for the caller's fee
    // field; the queue-time check remains the authority and may still refuse
    // (an account that moved, a reconciled operation).
    struct SpendFeeEstimate {
        uint64_t required_fee_una=0;
        uint64_t virtual_size=0;
        uint32_t actions=0;
        uint64_t account_revision=0;
    };
    static SpendFeeEstimate EstimateSpendFee(const CatalogEnrolled& inventory,uint32_t account,
        std::span<const orchard::WalletPayment> payments,std::span<const orchard::TransparentOutput> outputs,
        double min_fee_rate);
    // Capture the complete authenticated declared inventory in one transaction,
    // restore owned current/parent payloads after releasing this API's owners,
    // then authenticate/recheck the full capture before return. A caller's outer
    // lease remains its responsibility. Known generated-empty permits no stray
    // rows or schema initialization; unknown recovery/missing owners refuse.
    // This as-of observation is not authority to commit later wallet effects.
    static CatalogEnrolled ReadCatalogForReplay(
        WalletManager&,uint64_t session,const RuntimeAccountReplay&);
    // The same as-of observation for callers that only report it (the
    // wallet.orchard.* read RPCs). Restoring a catalog is the expensive part
    // of a read, and its result depends only on the wallet's captured bytes:
    // while those are unchanged, the catalog restored for them is returned
    // again. Capture and comparison run under the wallet lease; restoration
    // never does, so a reader cannot keep delivery waiting for it. The result
    // is immutable and shared; it is not authority for any wallet effect.
    static std::shared_ptr<const CatalogEnrolled> ObserveCatalogForReplay(
        WalletManager&,uint64_t session,const RuntimeAccountReplay&);
    // Drops the remembered observation (wallet closed or locked; tests).
    static void ForgetObservedCatalog();
    // How many observations restored a catalog instead of reusing one.
    static uint64_t ObservedCatalogRestores();
    // Delivery carries its catalog from one event to the next. Every catalog
    // recovery plan restores the wallet's captured bytes; that restore (the
    // whole current+retained inventory, ~12 s per event on a mainnet wallet)
    // is skipped when the fresh capture Rechecks equal to the bytes the last
    // restore or delivery commit produced and every account's delivery point
    // still resolves to its checkpoint in the caller's view. After a delivery
    // pass, RememberCatalogRecovery records the committed catalog against a
    // fresh capture, and publishes it to readers (ObserveCatalogForReplay).
    // Any other byte change (a send, shield, restore, foreign write) misses
    // and restores exactly as before. Cleared on lock and session change.
    static void RememberCatalogRecovery(WalletManager&,uint64_t session,
        const RuntimeAccountReplay&,const CatalogEnrolled&);
    static void ForgetCatalogRecovery();
    // Recovery plans that restored a catalog instead of reusing one.
    static uint64_t CatalogRecoveryRestores();
    // Moves on every ForgetCatalogRecovery (lock, auto-lock, session change).
    static uint64_t CatalogRecoveryGeneration();
    // Complete catalog captures taken by any path, since start.
    static uint64_t CatalogCaptures() noexcept;
    // Old states of accounts restored in full by catalog readings, since start.
    static uint64_t OldStatesRestored() noexcept;
    // Tests: on every reuse, also restore and require an identical catalog.
    static void VerifyCatalogRecoveryReuseForTest(bool);
    // Same complete catalog/current/reached/retained validation inside the
    // caller's active wallet lease and SQLite transaction. Read-only: never
    // starts, commits or rolls back that transaction, including on refusal.
    // The caller must acquire the immutable replay before wallet ownership and
    // retain its lease through subsequent effects and checked commit. This
    // enables account and transparent-store preflight in one SQL snapshot;
    // it does not itself authorize a receipt replacement or publish readiness.
    static CatalogEnrolled ReadCatalogForReplayInTransaction(
        WalletManager&,uint64_t session,const RuntimeAccountReplay&);
    // Recovery entry points use an immutable selected source view captured
    // before wallet ownership. Reconcile every referenced archive before/after
    // effects in the SAME account transaction. Missing ancestry/capacity refuses.
    static Applied ApplyForReplay(WalletManager&,uint64_t session,const Profile&,
        uint64_t expected_revision,const RuntimeAccountReplay&,uint64_t sequence);
    // v8.2.4 active retention bound. Retaining delivery adds one row per
    // account per event and OrchardOwnershipInventory refuses a wallet past
    // kMaxRows, so unbounded history made every Orchard wallet unusable after
    // ~65k events. For each catalog account whose retained rows exceed
    // kRetainedWindow+kRetainedSlack, keep the kRetainedWindow linked parents
    // of its current revision, authenticate them, delete the rest, and cut the
    // oldest kept parent link to zero (the shape recovery adoption already
    // installs). Its own transaction; call only after every account of a
    // delivery step has committed, never inside a catalog plan. Returns rows
    // deleted. A later rewind past the window scans the account again up to
    // the end of that rewind.
    // Retained rows share OrchardOwnershipInventory::kMaxRows (65,536) across
    // ALL accounts. kRetainedBudget (75%) is split evenly over the catalog's
    // accounts: each gets share=budget/accounts rows = window + slack, with
    // window capped at kRetainedWindow (256) and slack at kRetainedSlack (64).
    // A larger catalog shrinks both, so n*(window+slack) <= budget for every
    // catalog the format allows (<=1,024 accounts: window 24, slack 24).
    // New accounts stop at kMaxRetainedAccounts (128) so every wallet created
    // by this release keeps the full documented 256-parent rewind window:
    // 128*(256+64) = 40,960 <= 49,152. Only pre-cap catalogs (129-1,024
    // accounts) get a smaller window. Archive identities never retain rows
    // (OrchardOperationArchive uses non-retaining StageReplace only).
    static constexpr size_t kRetainedWindow=256,kRetainedSlack=64;
    static constexpr size_t kRetainedBudget=49152,kMaxRetainedAccounts=128;
    static size_t RetainedShareFor(size_t accounts) noexcept {
        return accounts?kRetainedBudget/accounts:kRetainedBudget;
    }
    static size_t RetainedSlackFor(size_t accounts) noexcept {
        const size_t half=RetainedShareFor(accounts)/2;
        return half<kRetainedSlack?half:kRetainedSlack;
    }
    static size_t RetainedWindowFor(size_t accounts) noexcept {
        const size_t window=RetainedShareFor(accounts)-RetainedSlackFor(accounts);
        return window>kRetainedWindow?kRetainedWindow:window;
    }
    static constexpr const char* kRewindBeyondWindow=
        "Orchard rewind is deeper than the retained history window";
    // Whether every account of the wallet has read the node's record up to this
    // point. Reads the accounts' stored positions only and restores nothing.
    static bool AccountsHaveRead(WalletManager&,const Profile&,const uint256& origin,const RuntimeOutboxCursor&);
    // A wallet file can come to a node whose record of the chain is another one:
    // the chain was downloaded again, or the file was copied to another folder.
    // Nothing above can read such an account. RescanOtherRecordAccounts scans it
    // from the first private block of this record up to its head and stores it
    // once, at that place: on the way, payments of long ago would hold their
    // coins again. Signed payments, the archive and issued addresses stay.
    // Only for a record that ends at the tip of a synced node. A shorter one may
    // still grow to the account's place.
    static bool HasOtherRecordAccounts(WalletManager&,uint64_t session,const RuntimeAccountReplay&);
    static size_t RescanOtherRecordAccounts(WalletManager&,uint64_t session,const RuntimeAccountReplay&);
    // window_for_test!=0 (tests only) prunes every account to that window
    // with no slack, so a test can drive the prune transaction directly.
    static size_t BoundRetainedHistory(WalletManager&,uint64_t session,const RuntimeAccountReplay&,
        size_t window_for_test=0);
    // Moves payments that are buried deep from the list of waiting ones, which is
    // small and part of every state of the account, to the encrypted archive. If
    // such a block is replaced after all, reconciling brings its payments back.
    // Only for a catalog that is at the head of this view. True if any moved: the
    // catalog must be read again then. `fence` runs before the commit.
    static bool ArchiveFinished(WalletManager&,uint64_t session,const RuntimeAccountReplay&,
        const CatalogEnrolled&,const std::function<void()>& fence={});
    static Applied ReconcileForReplay(WalletManager&,uint64_t session,const Profile&,
        uint64_t expected_revision,const RuntimeAccountReplay&);
    static Applied Connect(WalletManager&, uint64_t session, const Profile&,
        uint64_t expected_revision, const RestorePoint&, const RuntimeOutboxEvent&,
        const OrchardBlockCandidate&, const consensus::PreparedOrchardState&,
        std::span<const consensus::VerifiedOrchardAuthorizations>);
    // The parent revision comes from the current authenticated account payload,
    // never a caller-selected locator. Authenticate the retained revision and
    // check the immediate-parent scan before writes. Missing history refuses.
    static Applied Disconnect(WalletManager&, uint64_t session, const Profile&,
        uint64_t expected_revision, const RestorePoint&, const RuntimeOutboxEvent&,
        const OrchardBlockCandidate&, const RestorePoint& parent);
    static Applied Historical(WalletManager&, uint64_t session, const Profile&,
        uint64_t expected_revision, const RestorePoint&, const RuntimeOutboxEvent&);
    // ── Producer replay surface ──────────────────────────────────────────
    // Formerly reachable only through a ChainstateService friend grant. None
    // of the entry points below trust their caller: each authenticates the
    // session and lease, the catalog, and the supplied immutable replay in
    // its own transaction (or the caller's, where the name says
    // InTransaction), and refuses on any divergence. Restriction is by that
    // evidence, never by caller identity.
    static std::unique_ptr<OrchardAccount0RecoveryPlan> PrepareRecoveredAccount0(
        WalletManager&,uint64_t,const RuntimeAccountReplay&,bool restart);
    static void CommitRecoveredAccount0(WalletManager&,uint64_t,
        std::unique_ptr<OrchardAccount0RecoveryPlan>);
private:
    friend struct OrchardDetachedShieldSigningTestAccess;
    static std::unique_ptr<orchard::TransactionEnvelope> SignShieldWithRestorePoints(
        WalletManager&,uint64_t,const Profile&,const RuntimeAccountReplay&,const orchard::Hash&,
        std::span<const orchard::ResolvedInput>,std::span<const orchard::WalletPayment>,
        std::span<const orchard::TransparentOutput>,uint64_t,const consensus::OrchardCoinSnapshot&,OrchardProofJobs&,
        const std::function<RestorePoint(RuntimeOutboxCursor)>&);
    friend struct OrchardDetachedFinalizationTestAccess;
    friend class OrchardCatalogFinalizationPlan;
    static std::unique_ptr<OrchardCatalogFinalizationPlan> PrepareFinalizationWithRestorePoints(
        WalletManager&,uint64_t,const Profile&,const RuntimeAccountReplay&,const orchard::Hash&,
        std::optional<uint64_t>,OrchardProofJobs*,bool shield,
        std::span<const orchard::ResolvedInput>,std::span<const orchard::WalletPayment>,
        std::span<const orchard::TransparentOutput>,uint64_t,
        const std::function<RestorePoint(RuntimeOutboxCursor)>&);
public:
    // Never acquires a source owner. The producer retains its real validated
    // owner; an optional lexical callback rechecks that held source
    // immediately before this checked Ready/history COMMIT.
    static FinalizedProof CommitCatalogFinalization(WalletManager&,uint64_t,
        std::unique_ptr<OrchardCatalogFinalizationPlan>,const consensus::VerifiedOrchardAuthorizations&,
        const std::function<void()>& current_source={});
private:
    friend struct OrchardDetachedIssuanceTestAccess;
    friend struct OrchardDetachedProofReadTestAccess;
    enum class CatalogProofRequest { Any, Spend, Shield, StoredSpend, StoredShield };
    static RequestProof ReadCatalogProofWithRestorePoints(
        WalletManager&,uint64_t,const Profile&,const RuntimeAccountReplay&,
        CatalogProofRequest,const orchard::Hash&,std::span<const orchard::ResolvedInput>,
        std::span<const orchard::WalletPayment>,std::span<const orchard::TransparentOutput>,
        uint64_t,OrchardProofJobs&,
        const std::function<RestorePoint(RuntimeOutboxCursor)>&,bool resume_missing=false);
    static IssuedReceiver IssueCatalogWithRestorePoints(WalletManager&,uint64_t,
        const Profile&,const RuntimeAccountReplay&,orchard::WalletScope,bool creating,
        const std::function<RestorePoint(RuntimeOutboxCursor)>&);
    friend class OrchardCatalogCapture;
    friend class OrchardCatalogRecoveryPlan;
    friend class dinero::RuntimeWalletRecovery;
    friend struct OrchardDetachedRecoveryTestAccess;
public:
    enum class CatalogRecoveryAction { Observe, Apply, Reconcile };
    static std::unique_ptr<OrchardCatalogRecoveryPlan> PrepareCatalogRecovery(
        WalletManager&,uint64_t,const RuntimeAccountReplay&,CatalogRecoveryAction,uint64_t=0);
private:
    static std::unique_ptr<OrchardCatalogRecoveryPlan> PrepareCatalogRecoveryWithPoints(
        WalletManager&,uint64_t,const RuntimeAccountReplay&,CatalogRecoveryAction,uint64_t,
        const std::function<RestorePoint(RuntimeOutboxCursor)>&);
    static void CompleteCatalogRecoveryWithPoints(OrchardCatalogRecoveryPlan&,CatalogRecoveryAction,uint64_t,
        const std::function<RestorePoint(RuntimeOutboxCursor)>&);
public:
    static const CatalogEnrolled& CatalogRecoveryBefore(const OrchardCatalogRecoveryPlan&);
    static void RecheckCatalogRecoveryInTransaction(WalletManager&,uint64_t,const OrchardCatalogRecoveryPlan&);
private:
    static Applied CommitCatalogRecoveryAccount(WalletManager&,uint64_t,OrchardCatalogRecoveryPlan&,size_t,
        const std::function<void()>& current_source={});

    friend class dinero::RuntimeOrdinaryDelivery;
    friend struct OrchardDetachedCoverageTestAccess;
    static std::unique_ptr<OrchardCatalogCapture> PrepareCatalogForReplay(
        WalletManager&,uint64_t,std::shared_ptr<const RuntimeAccountReplay>);
    static std::unique_ptr<OrchardCatalogCapture> PrepareCatalogWithRestorePoints(
        WalletManager&,uint64_t,std::shared_ptr<const RuntimeAccountReplay>,
        const std::function<RestorePoint(RuntimeOutboxCursor)>&);
    // No restoration or source lookup occurs here. The caller owns FULL SQL
    // and selected-source checks through its subsequent effects and commit.
    static void RecheckCatalogCaptureInTransaction(WalletManager&,uint64_t,
        const std::shared_ptr<const RuntimeAccountReplay>&,const OrchardCatalogCapture&);
    friend struct OrchardDetachedCatalogTestAccess;
    // Shared implementation for the immutable replay point provider. A narrow
    // friend fixture wraps lookups to observe same-thread ownership; normal
    // callers always obtain every point from the supplied validated view.
    static CatalogEnrolled ReadCatalogWithRestorePoints(WalletManager&,uint64_t,
        const RuntimeAccountReplay&,const std::function<RestorePoint(RuntimeOutboxCursor)>&);
    friend struct OrchardDetachedOrdinaryPaymentTestAccess;
public:
    static std::unique_ptr<OrchardCatalogRecoveryPlan> PrepareOrdinaryPaymentForReplay(
        WalletManager&,const WalletSigningIdentity&,const RuntimeAccountReplay&);
private:
    static std::unique_ptr<OrchardCatalogRecoveryPlan> PrepareOrdinaryPaymentWithPoints(
        WalletManager&,const WalletSigningIdentity&,const RuntimeAccountReplay&,
        const std::function<RestorePoint(RuntimeOutboxCursor)>&);
public:
    static SignResult CommitOrdinaryPaymentForReplay(WalletManager&,const WalletSigningIdentity&,
        std::unique_ptr<OrchardCatalogRecoveryPlan>,const UnsignedTransaction&,const PendingPaymentIntent&);
    // The caller has already fenced a native v3 wallet's selected coins and
    // both transparent receipts. Authenticate every Orchard owner and exclude
    // its current input reservations in the same FULL transaction that signs
    // and stages an ordinary payment. No Orchard reservation is released.
    static SignResult SignNativeV3OrdinaryPayment(WalletManager&,const WalletSigningIdentity&,
        const UnsignedTransaction&,const PendingPaymentIntent&);
    static bool NativeV3OrdinaryPaymentInventoryReady(WalletManager&,const std::string& wallet_name);
    // The producer must keep signed intermediate bytes private until commit;
    // the signing path reauthenticates the catalog against the replay itself.
    static std::unique_ptr<orchard::TransactionEnvelope> SignShieldProofForReplay(
        WalletManager&,uint64_t,const Profile&,const RuntimeAccountReplay&,const orchard::Hash&,
        std::span<const orchard::ResolvedInput>,std::span<const orchard::WalletPayment>,
        std::span<const orchard::TransparentOutput>,uint64_t,const consensus::OrchardCoinSnapshot&,OrchardProofJobs&);
    static std::unique_ptr<OrchardCatalogFinalizationPlan> PrepareShieldFinalizationForReplay(
        WalletManager&,uint64_t,const Profile&,const RuntimeAccountReplay&,const orchard::Hash&,
        std::span<const orchard::ResolvedInput>,std::span<const orchard::WalletPayment>,
        std::span<const orchard::TransparentOutput>,uint64_t,OrchardProofJobs&);
private:
    struct SpendResult { std::unique_ptr<PreparedSpend> direct; std::unique_ptr<QueuedSpend> queued; };
    static SpendResult ReserveSpendForReplay(WalletManager&,uint64_t,const Profile&,uint64_t,
        const RuntimeAccountReplay&,const orchard::Hash&,std::span<const orchard::WalletPayment>,
        std::span<const orchard::TransparentOutput>,uint64_t,OrchardProofJobs*,bool bind_request=false,
        double min_fee_rate=0.0);

    friend struct OrchardDetachedSpendReservationTestAccess;
    static SpendResult ReserveSpendWithRestorePoints(WalletManager&,uint64_t,const Profile&,uint64_t,
        const RuntimeAccountReplay&,const orchard::Hash&,std::span<const orchard::WalletPayment>,
        std::span<const orchard::TransparentOutput>,uint64_t,OrchardProofJobs*,bool,
        const std::function<RestorePoint(RuntimeOutboxCursor)>&,double min_fee_rate=0.0);

    friend struct OrchardDetachedShieldReservationTestAccess;
public:
    struct ShieldResult { std::unique_ptr<PreparedSpend> direct; OrchardShieldRequest queued; };
    enum class ShieldRequestMode { Unbound, Exact, Stored };
    static std::unique_ptr<OrchardCatalogRecoveryPlan> PrepareShieldReservationForReplay(
        WalletManager&,uint64_t,const Profile&,uint64_t,const RuntimeAccountReplay&,const orchard::Hash&,
        std::span<const orchard::ResolvedInput>,std::span<const orchard::WalletPayment>,
        std::span<const orchard::TransparentOutput>,uint64_t,ShieldRequestMode,bool existing_only=false);
private:
    static std::unique_ptr<OrchardCatalogRecoveryPlan> PrepareShieldReservationWithPoints(
        WalletManager&,uint64_t,const Profile&,uint64_t,const RuntimeAccountReplay&,const orchard::Hash&,
        std::span<const orchard::ResolvedInput>,std::span<const orchard::WalletPayment>,
        std::span<const orchard::TransparentOutput>,uint64_t,ShieldRequestMode,bool,
        const std::function<RestorePoint(RuntimeOutboxCursor)>&);
public:
    static std::unique_ptr<QueuedSpend> TakePreparedShieldRetry(WalletManager&,uint64_t,OrchardCatalogRecoveryPlan&);
    static std::vector<orchard::ResolvedInput> ReadPreparedShieldCandidates(
        WalletManager&,uint64_t,const Profile&,uint64_t,const OrchardCatalogRecoveryPlan&);
    static std::vector<orchard::ResolvedInput> ReadPreparedSnapshotShieldCandidates(
        WalletManager&,uint64_t,const Profile&,uint64_t,const OrchardCatalogRecoveryPlan&,
        uint32_t,const uint256&,const std::string&);
    static RuntimeFundingCandidates ReadPreparedPostBaseCandidates(
        WalletManager&,uint64_t,const Profile&,const OrchardCatalogRecoveryPlan&,
        const RuntimeFundingCandidates&,const std::function<void()>& current_source);
    // Off-lock DATA work selection only; final retry still uses its unchanged
    // source-bound complete-catalog recheck before returning anything.
    static bool PreparedShieldNeedsInputSelection(const OrchardCatalogRecoveryPlan&);
    static ShieldResult CommitShieldReservation(WalletManager&,uint64_t,std::unique_ptr<OrchardCatalogRecoveryPlan>,
        std::span<const orchard::ResolvedInput>,std::span<const orchard::TransparentOutput>,OrchardProofJobs*,
        const AuthenticatedShieldInputs* = nullptr,double min_fee_rate=0.0);
private:
    static ShieldResult ReserveShieldForReplay(WalletManager&,uint64_t,const Profile&,uint64_t,
        const RuntimeAccountReplay&,const orchard::Hash&,std::span<const orchard::ResolvedInput>,
        std::span<const orchard::WalletPayment>,std::span<const orchard::TransparentOutput>,uint64_t,OrchardProofJobs*,bool existing_only=false);
    struct Owner;
};
} // namespace dinero::wallet
