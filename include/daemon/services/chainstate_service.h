#pragma once
#include <span>
#include "wallet/orchard_recovery_progress.h"
#include <array>
#include <stdexcept>
#include "daemon/mempool_transaction.h"
#include "daemon/mempool_chainstate_guard.h" // optional<span<...>> requires a complete element type on libc++ 15
#include "daemon/interfaces/ingress_types.h"
#include "consensus/csn_replay_data.h"
#include "daemon/replay_metadata_recovery.h"
#include "daemon/iservice.h"
#include "daemon/runtime_block_notifications.h"
#include "daemon/runtime_outbox_cursor.h"
#include "daemon/orchard_activation_handoff.h"
#include "p2p/orchard_phone_history_target.h"
#include "daemon/active_tip_classification.h"
#include "storage/chain_db.h"
#include "consensus/block_status_generation.h"
#include "common/annotated_mutex.h"
#include "wallet/utxo_index.h"
#include "wallet/runtime_funding_candidates.h"
#include "wallet/runtime_recovery_limits.h"
#include "interfaces/wallet_notifier.h"  // Phase 3D: Wallet event notifications
#include "consensus/utreexo_accumulator.h"  // v0.14.0.4: Utreexo enforcement
#include "consensus/header_convergence.h"  // #439: HeaderConvergence + pure rule
#include "consensus/activation_retry.h"  // preserve operationally-failed best-chain candidates
#include "consensus/orchard_snapshot_catalog.h"  // bounded snapshot-import cancellation
#include "consensus/block_index.h"  // Phase 41: BlockIndex graph for reorg logic
#include "consensus/utxo_snapshot.h"  // Phase 42: AssumeUTXO snapshot structures
#include "daemon/services/assumeutxo_lifecycle.h"  // AssumeUTXO fatal state machine
#include "daemon/services/unreadable_block_set.h"  // thread-safe unreadable-block tracking
#include "daemon/services/orchard_refused_blocks.h"  // refused Orchard blocks, damaged copies
#include "daemon/services/stateless_replay_shielded_decision.h"  // #356: marker-guard decision
#include "daemon/sync_stats_recorder.h"  // Forest checkpoint delta campaign phase 0
#include "daemon/reorg_log.h"
#include "consensus/block_validation.h"  // Reorg fix: Production consensus validator
#include "consensus/consensus_utxo_set.h"  // Phase 2: Pure in-memory UTXO set
#include "consensus/shielded/anchor_history.h"
#include "consensus/shielded/commitment_tree.h"
#include "consensus/shielded/nullifier_set.h"
#include "indexing/utxo_position_index.h"  // Phase 11a: Global UTXO → Utreexo position mapping
#include "p2p/orphan_block_pool.h"  // Phase C.1 v2: Orphan block handling for P2P relay
#include <memory>
#include <optional>
#include <tuple>
#include <string>
#include <vector>
#include <set>  // Phase 39: For std::set<std::string> completed_blocks_
#include <unordered_map>  // Phase 41: For BlockIndex storage
#include <unordered_set>
#include <map>  // Phase C.3: For in_flight_blocks_
#include <filesystem>  // Phase 42: For snapshot file paths
#include <thread>  // Phase 44: For background validation worker
#include <atomic>  // Phase 44: For thread-safe stop signal
#include <mutex>   // Phase 44: For background validation state protection
#include <condition_variable>  // #298: wake-on-store for background validation
#include <algorithm>
#include "daemon/orchard_light_reads.h"

// Phase C.1.5: Forward declaration for P2P message handlers
struct P2PMessage;

namespace dinero {

// Phase 39 Step 2: Forward declaration (header deleted)
class ChainManager;
class MempoolChainstateReadGuard;
class MiningChainstateReadGuard;
class OrchardMiningTemplate;
class OrchardBlockCandidate;
struct RecoveryTailBlock;
class OrchardBoundaryReplay;
class PreparedOrchardParent;
class PreparedHistoricalCatalogRange;
class PreparedOrchardCatalog;
class MempoolTransaction;
struct MempoolOrchardValidation;
struct MempoolSelectionValidation;
class BlockStorage;
class RuntimeBlockBody;
struct RuntimeOutboxCursor;
struct RuntimeOutboxPage;
struct RuntimeReorgReadmission;
class RuntimeAccountReplay;
struct SignResult;
struct WalletSigningIdentity;
struct UnsignedTransaction;
struct PendingPaymentIntent;
struct RuntimeEnrolledWalletRecoveryResult;
struct RuntimeOrchardCatalogRecoveryResult;
struct RuntimeImportedMixedRecoveryResult;
class WalletManager;
class RuntimeWalletOriginProjection;
class RuntimeWalletCoverageProjection;
class RuntimeWalletBalanceSnapshot;
struct FilePosition;  // #309: storage/block_storage.h

namespace orchard { class TransactionEnvelope; struct SigningDomain; struct ResolvedInput; struct WalletPayment; struct TransparentOutput; }
namespace wallet { struct OrchardPreparedSpend; struct OrchardQueuedSpend; class OrchardProofJobs; struct OrchardAccount0RecoveryProgress; }
namespace daemon {class DatadirGuard;}
namespace consensus {
    struct OrchardSnapshotSection;
    class VerifiedOrchardAuthorizations;
    class ValidatedOrchardBlock;
    class WalletUTXOAdapter;  // v2.2.0: Forward declare adapter (breaks header dependency)
    class ConsensusUTXOSet;   // Phase 2: Pure in-memory UTXO set (owns forest)
    class IConsensusUTXOSet;  // Phase 2: Consensus UTXO set interface
    class HeaderChainSelector;  // P2P fix: Header chain tracking for sync
    class HeaderStore;
    struct HeaderIndexEntry;    // Header-first sync index entry
    class ProofGossipManager;   // Phase 9.3+: Proof gossip prewarm/metrics
    enum class ConnectBlockResult : int;  // Scheduler drain connection classification
}

// Phase 9.2: Forward declarations for IPC oracle clients
namespace ipc {
    class ChainOracleClient;
    class TimeOracleClient;
    class TransactionOracleClient;
}

// Phase P.2: Forward declaration for BridgeNode (Utreexo proof serving)
namespace network {
    class BridgeNode;
    class StatelessNode;  // CSN reorg support
}

// AssumeUTXO mode exit: forward declaration of the genesis->base replay engine
// (full type included by chainstate_service.cpp for PromoteValidatedHistory).
namespace assumeutxo {
    class AssumeUtxoReplayEngine;
}
namespace pool {
    class PoolManager;  // Pool accounting lifecycle callbacks
}

/**
 * ChainstateService - Consensus-critical blockchain state service
 *
 * ═══════════════════════════════════════════════════════════════════════════
 * ARCHITECTURAL LAW (ONE DB Definition)
 * ═══════════════════════════════════════════════════════════════════════════
 * ChainstateService is a pure validation context.
 * It does NOT own, construct, or expose ChainDB.
 * All storage authority lives in ChainManager.
 *
 * ChainDB is constructed by DaemonApp and transferred to ChainManager.
 * ChainstateService receives read-only access via ChainManager.
 * ═══════════════════════════════════════════════════════════════════════════
 *
 * Manages blockchain state coordination and validation.
 * Handles block storage, chain validation, and UTXO management.
 *
 * Dependencies: Logger, Config
 *
 * Initialization order:
 * - Init() creates ChainManager (DaemonApp provides ChainDB separately)
 * - Start() initializes genesis block and loads chain state
 * - Stop() performs clean shutdown and flushes data
 */
class WalletManager;
// v8.2.4 (#939): issue every P2MR pool script an open native v3 P2MR target
// owes (one #945 cross-store issuance each, pool row adopted atomically with
// its watch script). Needs the unlocked wallet; throws on any failure. The
// runtime worker calls it before a Pending native wallet's coverage.
void FillNativeP2MRTargetsV3(WalletManager& wallet,uint64_t session);

class ChainstateService : public IService, public std::enable_shared_from_this<ChainstateService> {
    struct SelectedReadUse;
public:
    ChainstateService();  // v2.2.4: Out-of-line (WalletUTXOAdapter incomplete type)
    ~ChainstateService() override;  // v2.2.4: Out-of-line (WalletUTXOAdapter incomplete type)

    std::string Name() const override { return "Chainstate"; }

    bool Init(DaemonContext& ctx) override;
    bool Start() override;
    void Stop() override;

    // Service health
    bool IsHealthy() const override;
    std::string GetMetrics() const override;

    // Keeps this service's exact wallet index alive through a synchronous
    // operation. This is lifetime ownership, not a selected-chain snapshot.
    // Acquire before wallet database/index locks; Stop runs outside chain locks.
    // A closed or not-yet-created owner is distinct from a failed canonical
    // read or accounting commit. Deferred consumers may handle only this case.
    class WalletIndexUnavailable final : public std::runtime_error {
    public:
        using std::runtime_error::runtime_error;
    };
    class WalletIndexUse final {
    public:
        ~WalletIndexUse() noexcept;
        WalletIndexUse(const WalletIndexUse&)=delete;
        WalletIndexUse& operator=(const WalletIndexUse&)=delete;
        UTXOIndex& Index() const;
    private:
        friend class ChainstateService;
        explicit WalletIndexUse(std::shared_ptr<ChainstateService>);
        std::shared_ptr<ChainstateService> source_;
        const std::thread::id thread_=std::this_thread::get_id();
        UTXOIndex* index_=nullptr;
    };
    [[nodiscard]] static std::unique_ptr<WalletIndexUse> AcquireWalletIndexUse(
        std::shared_ptr<ChainstateService> source);
    // Classification only; does not certify a selected wallet's v3 receipt.
    bool HasFullArchiveWalletIndexV3() const;
    // Static source class for a v2 index bind: Orchard configured and no
    // stateless, compact, assumeutxo, snapshot or imported pre-base source.
    // An incomplete legacy wallet on this class needs the offline v3 upgrade
    // (WalletManager::MarkFullArchiveV2LegacySource); never auto-migrated.
    bool FullArchiveV2LegacySourceClass(const UTXOIndex& index);
    // A stateful node on an authenticated Orchard (v6) snapshot base. Its v2
    // wallet index has one delivery receipt and cannot be updated to v3.
    bool FullNodeStartedFromOrchardSnapshot();
    // Can a wallet created on this node now ever be credited by it? A wallet
    // created by 8.2 is a native wallet: it is served through the v3 wallet
    // index (a node synced from the first block), through an authenticated
    // Orchard (v6) snapshot base, or by compact/stateless storage. A stateful
    // node whose legacy (v2) wallet index still carries an older snapshot's
    // markers is none of these: the v3 upgrade refuses it for good, and a
    // native wallet created there replays the chain on every delivery pass
    // and is never credited (mainnet, a Windows desktop started from a
    // 52,287 snapshot: 1,100 DIN mined to a wallet that showed zero).
    // False only for that class; `why` then holds what to tell the user.
    bool NativeWalletServable(std::string* why);
    // Source-side capability hint for a current recovered transparent wallet.
    // Signing rechecks every condition and both wallet receipts under the
    // selected lock; this alone never authorizes a payment.
    bool RecoveredV3TransparentSendSourceReady();

    // Phase 39: ChainManager accessor (temporary - callers being migrated)
    ChainManager& chainManager();
    const ChainManager& chainManager() const;

    // Phase 39: ChainDB accessor (re-enabled after ChainManager deletion)
    // Callers should use this instead of chainManager()->GetChainDB()
    ChainDB* GetChainDB();
    const ChainDB* GetChainDB() const;

    // Phase 39: Set ChainDB pointer (called by DaemonApp during initialization)
    void setChainDB(ChainDB* db);
    // Initialization only. Runs after a durable successful chain activation; true
    // retires the callback, false retries on a later block.
    void SetPostConnectStorageCleanup(std::function<bool()> cleanup) {
        post_connect_storage_cleanup_ = std::move(cleanup);
        post_connect_storage_cleanup_warning_.reset();
    }
    // Initialization/lifetime handoff, never call with the selected lock held.
    // Raw fixtures remain supported but cannot start detached preparation.
    void setOwnedChainDB(std::shared_ptr<ChainDB> db);

    // Current selected activation parent only. Refuses recursive selected-lock
    // callers before I/O. Captures real storage owners briefly under the lock,
    // then reads and independently validates the hash-linked branch outside it.
    // A prepared result is not activation permission or an acknowledgment.
    [[nodiscard]] std::unique_ptr<PreparedOrchardParent> PrepareSelectedOrchardParent(bool prepare_catalog=true);
    // Read-only comparison against ALL current selected live/durable owners.
    // Result is valid only for this call, not a continuing readiness certificate.
    [[nodiscard]] std::optional<storage::LegacyRetirementRecord>
        CheckPreparedOrchardParent(const PreparedOrchardParent& prepared);

    // Flat-file body storage. Normally wired from DaemonContext by Init(); this
    // setter is the same shape as setChainDB above and lets a caller assemble a
    // minimal service around just ChainDB + BlockStorage.
    void setBlockStorage(std::shared_ptr<BlockStorage> storage) {
        block_storage_ = std::move(storage);
    }

    // Phase 11a: BlockValidator accessor (for BlockAcceptor to update Utreexo)
    consensus::BlockValidator* GetBlockValidator() { return block_validator_.get(); }
    const consensus::BlockValidator* GetBlockValidator() const { return block_validator_.get(); }

    // Phase 2: Direct access to consensus UTXO set
    consensus::IConsensusUTXOSet* GetConsensusUTXOSet() { return consensus_utxo_set_.get(); }
    const consensus::IConsensusUTXOSet* GetConsensusUTXOSet() const { return consensus_utxo_set_.get(); }

    // Execute a read-only walk of the authoritative in-memory UTXO set while
    // tip activation is excluded. Intended for snapshot-aware RPC/indexing
    // reads; callbacks must be short and must not call back into chainstate.
    bool ForEachActiveUTXO(
        const std::function<bool(const OutPoint&, const consensus::UTXOEntry&)>& callback) const;

    // Snapshot-safe point lookup used when resolving mempool spends while
    // ChainDB is still behind an active AssumeUTXO base.
    std::optional<consensus::UTXOEntry> GetActiveUTXO(const OutPoint& outpoint) const;
    // Resolve a frozen snapshot-base coin only when it belongs to the exact
    // active or canonically promoted AssumeUTXO lifecycle and its leaf is still
    // present in the live forest. Fail-closed: stale records and already-spent
    // leaves are never returned.
    std::optional<consensus::UTXOEntry> ResolveLivePreBaseCoin(
        const OutPoint& outpoint) const;
    // Checked counterpart for admission: NotFound is established absence or
    // an absent live leaf; storage/lifecycle failures retain an error status.
    StatusOr<consensus::UTXOEntry> ResolveLivePreBaseCoinChecked(
        const OutPoint& outpoint) const;
    // Block undo already has consensus authorization from the block being
    // connected and may run after that block removed the leaf. It therefore
    // requires exact active/promoted-base scoping, but deliberately not
    // live-leaf presence.
    std::optional<consensus::UTXOEntry> ResolvePreBaseCoinForUndo(
        const OutPoint& outpoint) const;

    // Scan the in-memory snapshot (AssumeUTXO) UTXO set for coins owned by
    // `wallet` and record them into the wallet's local UTXO table, advancing the
    // wallet's scan watermark to `base_height`. Complements the block-replay
    // rescan, which cannot see pre-base coins (no block bodies in headers-only
    // mode). Idempotent. Returns the number of owned coins recorded, or -1 if no
    // snapshot UTXO set is loaded. Used by the LoadSnapshot completion hook,
    // WalletService startup sweep, and wallet.importmnemonic when the mnemonic
    // is imported only after snapshot activation.
    int RescanWalletFromSnapshotUTXOs(WalletManager& wallet, uint32_t base_height);
    // Explicit pre-Orchard transparent recovery. Authenticates the retained
    // snapshot's complete live leaf coverage and selected post-base bodies,
    // then applies owned coins/history under one wallet transaction. Does not
    // replace keys or certify pre-base spent history/other wallet consumers.
    // Native v6 recovery (stages B+C of the design,
    // 2026-11-11-native-v6-wallet-recovery-design.md): with an Orchard-active
    // selected tip AND a configured wallet_recovery_v5_source (a V5 container
    // at exactly the activation parent), the base coin set comes from that
    // container and the activation..tip transparent effects from the verified
    // composed account replay (typed tail); reports the tip. While the replay
    // is not yet available the refusal is transient (retryable), unlike the
    // permanent no-source capability refusal. v6_partial_base_for_tests is
    // harness-only (no RPC sets it): it skips the typed tail, recovers ONLY
    // the PARTIAL base set (coins spent after activation still counted) and
    // reports the activation parent, never a client-visible scope.
    // Typed recovery outcome for the RPC layer (stage C step 4): the refusal
    // class drives retryable classification instead of a string match, and
    // composed_v6 marks the typed-tail composed recovery whose success scope
    // is transparent-current-coins-and-post-snapshot-history-v6.
    struct SnapshotRecoveryOutcome {
        enum class Refusal { None, Transient, PermanentCapability };
        Refusal refusal=Refusal::None;
        bool composed_v6=false;
    };
    std::optional<uint32_t> RecoverTransparentSnapshotWallet(
        WalletManager&,std::string* error=nullptr,uint64_t expected_session=0,
        bool v6_partial_base_for_tests=false,SnapshotRecoveryOutcome* outcome=nullptr);
    // Exact fresh imported activation parent only. Checked source/seed-bound
    // candidate discovery, NOT wallet history/index completion or coin authority.
    // Caller retains WalletUse/WalletIndexUse and holds no SQLite/selected owner.
    StatusOr<size_t> DiscoverSnapshotWalletCandidates(WalletManager&,uint64_t expected_session);
    // Explicit completed imported composition only; null means another source.
    // Complete catalog/body/cohort checked DATA; failure NEVER falls back to a
    // trusted ordinary balance. Caller owns WalletUse/WalletIndexUse, no lease.
    StatusOr<std::shared_ptr<const RuntimeFundingCandidates>> getRuntimeFundingCandidates(
        WalletManager&,uint64_t expected_session);
    // Conservative source-composition refusal only. Completed imported compact
    // startup/Orchard delivery has no supported mixed ordinary/index baseline
    // reconciliation yet. False is NOT wallet readiness or a balance receipt.
    // No SQLite/schema/identity/progress writes or candidate coin authority.
    bool requiresImportedRuntimeBalanceReconciliation() const;
    // Independently replay and own selected historical bodies before wallet
    // effects. Returns the captured height, not lasting chain/wallet readiness.
    // Bounded archival/stateful pre-Orchard support; failures never substitute
    // mutable or unvalidated source. Caller must not hold a wallet lease.
    std::optional<uint32_t> RescanWalletFromSelectedHistory(
        WalletManager&, int start_height, int gap_limit, std::string* error = nullptr);


    // v7 shielded pool state accessors.
    consensus::shielded::CommitmentTree* GetShieldedCommitmentTree() { return &shielded_tree_; }
    const consensus::shielded::CommitmentTree* GetShieldedCommitmentTree() const { return &shielded_tree_; }
    consensus::shielded::NullifierSet* GetShieldedNullifierSet() { return &shielded_nullifiers_; }
    const consensus::shielded::NullifierSet* GetShieldedNullifierSet() const { return &shielded_nullifiers_; }
    const consensus::shielded::AnchorHistory& GetShieldedAnchorHistory() const { return shielded_anchor_history_; }

    // Composite state hash: SHA256 over the bytes of every container
    // that crosses the reorg boundary (utreexo forest commitment +
    // numLeaves; shielded tree root + size; nullifier set size; anchor
    // history size, last height, last root). Used by the
    // ShieldedReorgInvertibility property test to assert byte-equality
    // across Connect/Disconnect/Connect cycles. Reproducible across
    // restarts and across nodes at the same tip — any drift in any
    // tracked container changes the hash.
    uint256 ComputeShieldedReorgStateHash() const;

    /// Shielded-state root: the fingerprint a future block-header commitment
    /// would carry (`consensus::shielded::ComputeShieldedRoot`). Distinct from
    /// ComputeShieldedReorgStateHash — it excludes the utreexo forest, which
    /// `header.utreexo_root` already commits, and length-prefixes each
    /// variable-length section. Committed nowhere yet; read-only.
    /**
     * Why a shielded root could not be produced. "Unreadable" and "busy" are
     * different facts and an operator needs to be able to tell them apart.
     */
    enum class ShieldedRootStatus : uint8_t {
        Ok                     = 0,
        NullifierSetUnreadable = 1,  ///< enumeration failed; see NullifierSet
        StateBusy              = 2,  ///< shielded state is being mutated
    };

    /**
     * Serialized against shielded-state mutation.
     *
     * The three containers this reads -- tree, nullifier set, anchor history --
     * are mutated together while a block connects. Reading them without the
     * lock let an RPC poll observe the tree already appended and the nullifier
     * batch not yet inserted: a root corresponding to no state the chain ever
     * had. Advisory or not, a torn value is worse than no value.
     *
     * TRY-lock, not lock: an operator RPC must never queue behind block
     * connection, and the deterministic barrier hooks can park a connect
     * thread inside this critical section, which would turn a blocking
     * acquire into a hang. Busy is reported, never waited out.
     */
    std::optional<uint256> ComputeShieldedRoot(
        ShieldedRootStatus* status = nullptr) const;

    /**
     * state_commitment_v1: predict the POST-BLOCK shielded root for a
     * candidate block template (the value the coinbase DNRS commitment must
     * carry). Thin locked wrapper over the pure
     * consensus::shielded::PredictPostBlockShieldedRoot — the mining-side
     * twin of the connect tail. Blocking acquire (unlike ComputeShieldedRoot
     * above): a template without a commitment is an invalid block under
     * enforcement, so the assembler waits a connect out rather than
     * publishing one. nullopt = undecodable bundle or unreadable nullifier
     * set; the caller must not build an enforced-height template from it.
     */
    std::optional<uint256> PredictPostBlockShieldedRootForTemplate(
        const std::vector<Transaction>& txs, uint32_t height);

    // Phase 3b step 3 part 2 — startup verification of the journal
    // row §1.4 names. After ActivateBestChain settles on the
    // canonical tip and the in-memory shielded state is loaded,
    // this method looks up
    //   consensus_journal:<height_be_hex>:<tip_hash_hex>
    // in ChainDB. If the row exists, it compares the stored DSRH v2
    // hex against the live state's ComputeShieldedReorgStateHash().
    //   - match  → log info, return true
    //   - absent → log info (pre-flag-on blocks don't have rows;
    //              not an error). Return true.
    //   - mismatch → enter consensus safe mode with reason
    //                "consensus_journal_state_mismatch", refuse
    //                template generation + block connect, require
    //                operator safemode.exit. Return false.
    //
    // The optional behavior above is historical only. A selected/persisted
    // Orchard tip or retirement receipt requires the mandatory typed startup
    // audit and restored stateful view, independent of the legacy flag. Missing
    // rows, unsupported runtime/profile or inconsistent local state enter safe
    // mode and return false. ActivateBestChain must stop without consuming its
    // startup verification flag. This method acquires the activation lock.
    bool VerifyConsensusJournalAtActiveTip();

    // Phase 11a: Utreexo forest accessor (for extracting root hash)
    // Phase 2: Forest now owned by ConsensusUTXOSet
    consensus::UtreexoForest* GetUtreexoForest() {
        return consensus_utxo_set_ ? &consensus_utxo_set_->GetForest() : nullptr;
    }
    const consensus::UtreexoForest* GetUtreexoForest() const {
        return consensus_utxo_set_ ? &consensus_utxo_set_->GetForest() : nullptr;
    }

    // Phase 8: Set validation mode (called by DaemonApp during initialization)
    void setValidationMode(consensus::ValidationMode mode);

    // Phase 40: Chain Activation (foundation for reorg logic)
    // Activates the best chain tip and notifies dependent services
    // Phase 41: Now includes full reorg logic via BlockIndex graph
    // False when another thread was already at it and nothing was tried here.
    bool ActivateBestChain();

    // Phase 41: BlockIndex Management
    // Create or find block index entry in the chain graph
    class CBlockIndex* FindBlockIndex(const uint256& hash);
    class CBlockIndex* AddBlockIndex(const BlockHeader& header, uint32_t height);
    void UpdateChainwork(class CBlockIndex* block_index);
    // True when the block was eligible and is now in the candidate set.
    bool AddCandidate(class CBlockIndex* block_index);
    void RemoveCandidate(class CBlockIndex* block_index);
    // `except`: look for the best one besides this block.
    class CBlockIndex* GetBestCandidate(const uint256* except = nullptr);

    // #309: candidate eligibility for reorg targets. A not-yet-validated side
    // branch is a legitimate reorg target if its whole branch back to a connected
    // (BLOCK_VALID_CHAIN) base has block bodies present; full per-block validation
    // is deferred to the reorg ConnectTip walk (the Bitcoin Core model). Requiring
    // BLOCK_VALID_CHAIN up front wedged a node on its own minority fork because a
    // multi-block side branch can never pre-validate (its parent's UTXO state is
    // not applied until connected).
    bool IsReorgCandidateEligible(class CBlockIndex* block_index);
    bool HasBranchDataToConnectedBase(class CBlockIndex* block_index);

    // Phase 41: Reorg Execution
    // Find common ancestor of two chains
    class CBlockIndex* FindFork(class CBlockIndex* a, class CBlockIndex* b);
    // Disconnect blocks from old chain
    bool DisconnectTip(class CBlockIndex* tip_to_disconnect);
    // Connect blocks to new chain
    // out_consensus_invalid (#309/I2): set true ONLY when the failure came from
    // BlockValidator::ConnectBlock (a consensus-rule violation), so the reorg
    // driver can permanently reject a consensus-invalid speculative branch
    // (mark BLOCK_FAILED_VALID) instead of looping, while leaving operational
    // failures (missing-utxo, I/O) un-poisoned.
    bool ConnectTip(class CBlockIndex* tip_to_connect, std::string* out_error = nullptr,
                    bool* out_consensus_invalid = nullptr);
    enum class StoredBodyBindingResult { Bound, Quarantined, StorageError };
    // Used before both ordinary connect and the CSN reorg replay path, which
    // deliberately bypasses ConnectTip. StorageError must abort activation.
    StoredBodyBindingResult QuarantineIfStoredBodyUnbound(
        class CBlockIndex* index, const Block& body);
    bool QuarantineStoredBodyForReplacement(class CBlockIndex* index);
    // The same for a body whose block has no index entry yet.
    bool QuarantineStoredBodyForReplacement(const uint256& hash, class CBlockIndex* index);

    // Mixed-body transitions require a complete typed consumer implementation.
    // Absence/refusal prevents the durable write; this is not an optional event.
    // Configured legacy IPC or extra-wallet consumers refuse installation until
    // they have typed durable adapters. Non-null legacy registration while a
    // provider is installed also refuses; disconnected sockets are not absence.
    void setRuntimeBlockNotifications(std::shared_ptr<RuntimeBlockNotifications>);


    // CSN reorg: Bookkeeping-only connect (no ConnectBlock, no forest mutation).
    // Writes coin changes, an UndoRecord (spent/created + shielded fields),
    // the caller's pre-state-derived replay delta (atomic with the tip),
    // shielded frontier/anchor/marker/nullifier state, tip pointer, height
    // index, notifications. Used after StatelessNode::ReplayBlock() has
    // already advanced the forest. `shielded_undo` is the BlockUndo the
    // caller built while applying this block's shielded section (pass
    // nullptr when no shielded apply preceded this call, e.g. ConnectTip's
    // stateless-replay branch) — its pre_block_shielded_frontier /
    // pre_reset_shielded_epoch feed the persisted UndoRecord so a later
    // DisconnectTip-CSN can roll this block back. For a shielded-bearing
    // block with no usable shielded undo (nullptr, or frontier unset), the
    // undo write is SKIPPED with a loud warning so a later disconnect of
    // that block fails loudly ("Missing undo data") instead of silently
    // skipping the shielded rollback.
    bool CommitConnectedBlockBookkeeping(class CBlockIndex* block_index, const Block& block,
                                         const consensus::UtreexoDelta& replay_delta,
                                         const consensus::BlockUndo* shielded_undo,
                                         std::string* out_error = nullptr);

    // Phase 41: Active chain tip (replaces ChainDB getTip for consensus)
    class CBlockIndex* GetActiveTip() const { return active_tip_; }

    /**
     * Does `parent_hash` name the ACTIVE consensus tip?
     *
     * This is the classification block acceptance must use. The alternative --
     * comparing against ChainDB::getTip() -- is wrong during background
     * replay, and wrong in a way that matters: active_tip_ is deliberately
     * restored to the snapshot base while the DURABLE ChainDB tip trails
     * behind it. A child of the base is a genuine main-chain extension, and
     * the stale database tip is what misclassified it as a side chain.
     *
     * That misclassification is what forced the deferred base-child precheck
     * exemption, which in turn disabled accept-time INVALID_UTREEXO_ROOT
     * rejection for exactly that block. Classifying correctly removes the need
     * for the exemption and restores the rejection.
     *
     * CALLER MUST HOLD activation_mutex_. Not a formality: promotion moves
     * active_tip_, so an unsynchronized read can observe a tip mid-transition
     * and produce a torn classification. Asserted, not documented -- the
     * assert throws, so a caller that drops the lock fails loudly rather than
     * racing silently.
     */
    bool ExtendsActiveTipLocked(const uint256& parent_hash) const {
        AssertActivationLockHeld("ExtendsActiveTipLocked");
        const CBlockIndex* tip = active_tip_;
        // One rule, shared with the unit tests, so the daemon path and the
        // tested path cannot diverge.
        const std::optional<uint256> tip_hash =
            tip ? std::optional<uint256>(tip->GetBlockHash()) : std::nullopt;
        return daemon::ClassifyExtension(tip_hash, parent_hash) ==
               daemon::ExtensionClass::ExtendsActiveTip;
    }

    // Block invalidation (production-safe, all networks)
    // Mark a block and all descendants as invalid; disconnect from active chain if needed.
    // The caller that undoes a branch in parts leaves the choice of the next
    // chain to the last part.
    bool InvalidateBlock(const uint256& hash, std::string& error, bool choose_next_chain = true);
    // Clear invalid flags from a block and descendants; re-evaluate for best chain.
    bool ReconsiderBlock(const uint256& hash, std::string& error);
    // Blocks that an older version connected are not checked again, so a node
    // that is updated after the start of the Dinero pool could stay on a branch
    // the network refuses. Undo such a branch from its first block with an
    // old-format private transaction. Run once at start-up, before any peer.
    // False: there is such a branch and it could not be undone.
    bool LeaveOldShieldedRulesBranch(std::string& error);

    // Regtest maintenance helpers (used by invalidateblock path)
    // Rebind in-memory active tip pointer to a specific block hash.
    bool ForceSetActiveTip(const uint256& hash, std::string& error);
    // Restore in-memory Utreexo forest from persisted checkpoint at given height.
    bool RestoreUtreexoCheckpoint(uint32_t height, std::string& error);
    // Reload in-memory consensus UTXO cache from ChainDB tip state.
    bool ReloadConsensusUTXOFromDB(std::string& error);
    // Verify canonical chainstate alignment (active tip vs persisted ChainDB tip).
    bool IsCanonicalStateAligned(std::string* reason = nullptr) const;

    // Operator repair tool for legacy metadata drift surfaced by the
    // startup undo audit. Dry-run by default: scans active-chain tail
    // blocks and reports whether missing BLOCK_HAVE_UNDO flags can be
    // safely re-stamped from already-readable flatfile undo metadata.
    // Apply mode only sets BLOCK_HAVE_UNDO when the existing metadata
    // still has a non-zero undo position/size and the referenced bytes
    // read + deserialize + structurally match the block body.
    struct UndoMetadataRestampEntry {
        uint32_t height{0};
        uint256 hash;
        uint32_t status_flags{0};
        uint32_t undo_file{0};
        uint32_t undo_pos{0};
        uint32_t undo_size{0};
        bool has_undo_flag{false};
        bool undo_readable{false};
        bool undo_decodable{false};
        bool block_readable{false};
        bool restampable{false};
        bool repaired{false};
        std::string reason;
    };

    struct UndoMetadataRestampReport {
        bool apply{false};
        uint32_t scanned{0};
        uint32_t restampable{0};
        uint32_t repaired{0};
        uint32_t failed{0};
        std::vector<UndoMetadataRestampEntry> entries;
    };

    UndoMetadataRestampReport AuditUndoMetadataForRestamp(uint32_t max_blocks_back,
                                                          bool apply,
                                                          bool include_ok);

    // Regtest-only test hook: clears only the BLOCK_HAVE_UNDO bit while
    // preserving undo_file/undo_pos/undo_size, so integration tests can
    // prove the auditor detects and repairs the exact historical drift.
    bool DebugClearUndoFlagForBlock(const uint256& hash, std::string& error);

    // CSN reorg support: Wire StatelessNode for forest checkpoint restore
    void setStatelessNode(std::shared_ptr<network::StatelessNode> sn) {
        stateless_node_ = std::move(sn);
        // Init precedes P2P wiring. Revisit stored candidates once replay is
        // available, including equal-height branches with greater work.
        replay_metadata_retry_activation_.store(true);
    }
    // Pool accounting support: Wire PoolManager for confirmation/orphan updates
    void setPoolManager(std::shared_ptr<pool::PoolManager> manager) { pool_manager_ = std::move(manager); }

    // CSN reorg reset signal: OnUtxoBlock handler checks this to reset next_validate_height
    uint32_t ConsumeCSNReorgResetHeight() {
        return csn_reorg_reset_height_.exchange(0);
    }

    // Phase 43: Safe Mode Management (Deep Reorg Protection)
    // Safe mode prevents mining during dangerous chain conditions
    bool IsInSafeMode() const { return safe_mode_active_ || deep_reorg_pause_; }
    std::string GetSafeModeReason() const { return safe_mode_reason_; }

    /// Read-only observability: reorganisations recorded this process lifetime.
    /// Exposed over RPC as reorg.status. Never consulted by consensus logic.
    const ReorgLog& GetReorgLog() const { return reorg_log_; }
    void EnterSafeMode(const std::string& reason);
    // Pauses mining and payments like any safe mode, but reports the network,
    // not a fault in this node's state: the node must still finish the switch
    // and keep following the chain.
    void EnterDeepReorgSafeMode(const std::string& reason);
    void RequestChainstateRecovery(const std::string& reason,
                                   const std::string& source_tag = "[external]");
    void ExitSafeMode();

    // Phase 43: Reorg depth threshold for safe mode
    static constexpr int DEEP_REORG_THRESHOLD = 100; // Blocks
    // Tests may lower it; 0 means "use the default".
    static inline std::atomic<int> test_deep_reorg_threshold{0};

    // Crash Safety: Incomplete reorg detection
    // Returns true if an incomplete reorg was detected on startup
    // Signals that wallet should be rescanned to verify balance integrity
    bool WasIncompleteReorgDetected() const { return incomplete_reorg_detected_; }

    // Rebuild transaction index for all blocks (one-time backfill)
    // Returns {indexed_blocks, indexed_txs} or error
    std::pair<uint64_t, uint64_t> RebuildTxIndex();

    // Phase 42: AssumeUTXO Snapshot Export/Import
    // Export current UTXO set to snapshot file
    consensus::SnapshotExportResult ExportSnapshot(const std::filesystem::path& snapshot_path, bool compact_export = false);
    // Load UTXO set from snapshot file (fast sync)
    // persisted_base_rehydrate is reserved for startup recovery of the exact
    // base already recorded in the durable AssumeUTXO lifecycle. Fresh imports
    // must use the default and satisfy the full header burial rule.
    consensus::SnapshotImportResult LoadSnapshot(const std::filesystem::path& snapshot_path,
                                                 bool persisted_base_rehydrate = false);
    // RPC import of the configured first-run snapshot shares the bootstrap
    // single-flight state with the automatic loader. A successful manual load
    // must publish Loaded so wallet creation can leave the pending guard.
    consensus::SnapshotImportResult LoadSnapshotFromRpc(const std::filesystem::path& snapshot_path);

    // Phase 42: AssumeUTXO State Management
    bool IsAssumeUTXOActive() const { return assumeutxo_active_; }
    uint256 GetAssumeUTXOBaseBlock() const {
        std::lock_guard<std::mutex> lock(assumeutxo_base_block_mutex_);
        return assumeutxo_base_block_;
    }

    /// Current operator-decision generation (consensus/block_status_generation.h).
    /// Acceptance captures this BEFORE processing and must not preserve or
    /// write failure flags if it has advanced by commit time.
    /// Throws unless the caller holds the activation lock. Lets external
    /// consensus paths (BlockAcceptor) assert the same invariant.
    void AssertActivationLockHeld(const char* where) const {
        activation_mutex_.AssertHeld(where);
    }

    /**
     * Read the persisted counter, keeping "absent" and "unreadable" apart.
     *
     * Replaces a bare-number accessor that returned 0 for a missing chain_db,
     * a failed read, an absent key AND a genuine generation 0. Callers deciding
     * whether an operator status decision landed cannot use that: on a chain
     * where no invalidate/reconsider has run, a failed read compared EQUAL to
     * the true value and the decision proceeded on unknown state.
     */
    consensus::GenerationRead ReadBlockStatusGeneration() const;

    /// Stage the next checked operator-decision generation in the caller's
    /// batch. Requires the activation lock. An unreadable/saturated counter or
    /// unavailable database refuses without staging a generation. The caller
    /// must commit the batch with its status decision before publishing memory.
    std::optional<consensus::BlockStatusGeneration> StageNextBlockStatusGeneration(
        const ChainWriteToken& token, rocksdb::WriteBatch& batch);
    uint32_t GetAssumeUTXOBaseHeight() const { return assumeutxo_base_height_; }
    // Mirrors GetConfig().assumeutxo_forward_connect -- the same source the
    // deferral gate reads. Defined out-of-line so this header need not pull
    // in the config. Used by BlockAcceptor to tell classic deferred mode
    // (where ChainDB's tip trails the snapshot base) from forward-connect
    // mode (where the tip legitimately advances past it).
    bool IsAssumeUTXOForwardConnectEnabled() const;
    // Resolve canonical identity without assuming the durable height index is
    // complete. During AssumeUTXO, pre-base height entries are deliberately
    // withheld until background validation promotes the history; active-tip
    // ancestry and the PoW-validated header chain remain authoritative.
    bool ResolveCanonicalBlockHash(uint32_t height, uint256& out_hash) const;
    // Wallet recovery must remain available after background validation
    // promotes the snapshot and clears assumeutxo_active_. Snapshot-bootstrapped
    // nodes still lack pre-base block bodies after promotion, so a wallet opened
    // or imported later must scan the configured snapshot UTXO section.
    uint32_t GetSnapshotWalletRecoveryBaseHeight() const;

    // Fatal-state-machine lifecycle (docs/design/assumeutxo-fatal-state-machine.md).
    // Never nullptr after Initialize(); guarded internally.
    assumeutxo::AssumeUtxoLifecycle* GetAssumeUtxoLifecycle();

    // Operator reset for fatal_mismatch: atomically calls lifecycle OperatorReset
    // then clears persisted AssumeUTXO metadata so post-reset restarts don't
    // recreate the legacy-upgrade hole. Returns false if the token is wrong or
    // the lifecycle is not in FatalMismatch; true on success.
    bool ResetAssumeUtxoFatalState(const std::string& confirm_token);

    // Phase 44: Background Validation (makes AssumeUTXO production-safe)
    enum class BackgroundValidationStatus {
        NotStarted,     // No validation in progress
        InProgress,     // Validating blocks from genesis
        Completed,      // Validation succeeded, UTXO sets match
        Failed          // See error_message. Only a verified mismatch implies a bad snapshot.
    };

    struct BackgroundValidationProgress {
        BackgroundValidationStatus status;
        uint32_t current_height;      // Height currently being validated
        uint32_t target_height;       // Snapshot base height (validation goal)
        uint32_t blocks_validated;    // Total blocks validated so far
        double progress_percent;      // Percentage complete (0.0 - 100.0)
        std::string error_message;    // Error details if status == Failed
    };

    // Start background validation of assumed UTXO set
    void StartBackgroundValidation();
    // Signal only. Stop still joins the worker before releasing chain storage.
    void RequestBackgroundValidationStop();
    // Signal the one-time snapshot importer to unwind before daemon shutdown
    // waits for selected-chain ownership. This does not stop a live replay.
    void RequestSnapshotImportStop() noexcept;
    // Get current validation progress
    BackgroundValidationProgress GetBackgroundValidationProgress() const;
    // Check if background validation is complete and successful
    bool IsBackgroundValidationComplete() const;

    // #298 no-progress hang watchdog. Call from an always-running periodic
    // loop that is INDEPENDENT of the bg-validation worker thread (the p2p
    // scheduler tick loop). Emits one loud, timestamped ERROR marker when
    // NEITHER the bg-validation height NOR the foreground tip height has
    // advanced for > kHangWatchdogMinutes while validation is in progress —
    // turning a silent multi-hour wedge into a capturable gdb hint. Diagnose
    // only; never restarts anything. Cheap and lock-light; safe to call ~5s.
    static constexpr int kHangWatchdogMinutes = 15;
    void CheckHangWatchdog();

    // Phase 45: Snapshot-accelerated IBD (Initial Block Download fast sync)
    enum class IBDStatus {
        NotInIBD,           // Node is synced, not in IBD
        InIBD,              // Node is syncing (traditional IBD)
        SnapshotBootstrap,  // Node loaded snapshot, immediately usable
        IBDComplete         // IBD finished successfully
    };

    struct IBDProgress {
        IBDStatus status;
        uint32_t local_height;        // Our current chain height
        uint32_t network_height;      // Estimated network height (0 if unknown)
        uint32_t blocks_remaining;    // Blocks left to sync (0 if synced)
        double sync_percent;          // Percentage synced (0.0 - 100.0)
        bool snapshot_loaded;         // True if bootstrapped from snapshot
        bool services_ready;          // True if node can serve RPC/mining/wallets
    };

    // Detect if node is in Initial Block Download
    bool IsInIBD() const;
    // Get IBD progress information
    IBDProgress GetIBDProgress() const;

    // ═══════════════════════════════════════════════════════════════════════
    // Canonical sync snapshot (issue #439)
    //
    // Header-chain convergence is a DISTINCT state from the three that already
    // exist here. Do not conflate them; see
    // docs/architecture/sync-state-behavior-matrix.md.
    //
    //   1. header convergence  — this snapshot: does the active chain match the
    //                            best known header chain?
    //   2. initial-download    — IsInIBD(): should we be downloading rather
    //      policy                than trusting our tip? (network-height and
    //                            snapshot aware; UNCHANGED by #439)
    //   3. service readiness   — AreServicesReady()
    //   4. AssumeUTXO ready    — assumeutxo + IsBackgroundValidationComplete()
    //                            (e.g. CanPruneNow())
    //
    // A snapshot node at convergence with background validation still running
    // must simultaneously report Converged, services READY, and prune-unsafe.
    // Collapsing these would break at least one consumer.
    // ═══════════════════════════════════════════════════════════════════════

    // The convergence vocabulary and rule live in the tiny standalone header
    // consensus/header_convergence.h so the behavior-matrix test can exercise
    // them without pulling in RocksDB and the rest of the daemon. Aliased here
    // so consumers keep using ChainstateService::HeaderConvergence.
    using HeaderConvergence = dinero::consensus::HeaderConvergence;

    // The snapshot VALUE TYPE lives in consensus/header_convergence.h alongside
    // the rule, so tests exercise the production IsConverged() directly rather
    // than re-implementing it. Aliased so consumers keep using
    // ChainstateService::SyncSnapshot.
    using SyncSnapshot = dinero::consensus::SyncSnapshot;

    /**
     * @brief Single canonical source of header-chain sync facts.
     *
     * Value-returning and lock-safe: the best header is copied out of
     * HeaderChainSelector under its mutex (GetBestHeaderCopy), so no pointer
     * escapes and no field is read outside the lock. Consumers must use this
     * rather than reaching into HeaderChainSelector themselves.
     *
     * Convergence compares HASHES, not heights: an equal-height reorg
     * (same height, different hash) is NOT convergence.
     */
    SyncSnapshot GetSyncSnapshot() const;

    /**
     * @brief The convergence rule, as a pure function.
     *
     * Extracted so the behavior matrix
     * (docs/architecture/sync-state-behavior-matrix.md) can be tested directly
     * — cold start, headers-ahead, convergence, equal-height reorg, missing
     * inputs and restart are all decided here, without standing up a
     * ChainstateService, a ChainDB or a peer.
     *
     * Fails closed: any missing input yields Unknown.
     * Compares hashes, never heights.
     */
    static HeaderConvergence ComputeConvergence(bool has_best_header,
                                                const uint256& best_header_hash,
                                                bool has_active_tip,
                                                const uint256& active_tip_hash) {
        return dinero::consensus::ComputeHeaderConvergence(
            has_best_header, best_header_hash, has_active_tip, active_tip_hash);
    }

    // Forest checkpoint delta campaign phase 0
    // (docs/design/forest-checkpoint-deltas.md): per-block connect latency +
    // forest-checkpoint write volume, for getsynchealth /
    // getsnapshotbootstrapstatus and the campaign's A/B baseline.
    SyncStatsRecorder::Snapshot GetSyncStatsSnapshot() const {
        return sync_stats_.GetSnapshot();
    }
    // CSN validation worker's extra full-forest checkpoint write
    // (daemon_app CSN reorg-support path).
    void RecordCsnForestCheckpoint(uint64_t bytes) {
        sync_stats_.RecordCsnCheckpoint(bytes);
    }
    // Update estimated network height (called by P2PService on peer connect)
    void UpdateNetworkHeight(uint32_t peer_height) {
        uint32_t observed = ibd_network_height_.load(std::memory_order_relaxed);
        while (peer_height > observed &&
               !ibd_network_height_.compare_exchange_weak(
                   observed, peer_height, std::memory_order_relaxed)) {}
    }
    // A peer has shown every header it has, and the headers carry the minimum
    // work of this network. From then on they say how high the network is. That
    // peer may be behind itself, so others that report more have a minute to
    // show it.
    void NoteHeadersComplete(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        auto first = headers_complete_since_.load(std::memory_order_relaxed);
        while (now < first &&
               !headers_complete_since_.compare_exchange_weak(first, now, std::memory_order_relaxed)) {}
    }
    bool NetworkHeadersKnown() const;
    // The best valid header, or before that the height that peers reported.
    // 0 if nothing is known.
    uint32_t GetNetworkHeight() const;
    // Attempt to bootstrap from snapshot during IBD
    bool TrySnapshotBootstrap(const std::filesystem::path& snapshot_path);

    // FIX 2 (issue #186): deferred snapshot bootstrap. A configured
    // `assumeutxo_snapshot` cannot be loaded at startup (the base block isn't on
    // our header chain yet) and must not pre-empt block download from genesis.
    // The base height/hash are PEEKED at startup and a "pending" state is set;
    // block download is deferred until headers reach the EXACT base hash, then
    // the snapshot loads. If headers pass the base height without the base hash
    // appearing (stale/orphaned snapshot), pending is cleared and the node falls
    // back to full IBD — it never blocks forever.
    // Defer block download while the bootstrap is Pending (awaiting base hash)
    // OR Loading (a thread is importing the snapshot) — never connect blocks
    // concurrently with the load.
    // See started_flag_: true once Start() completes, false after Stop().
    // Safe to poll from any thread.
    bool IsStarted() const { return started_flag_.load(); }

    // Snapshot bootstrap lifecycle (see snapshot_bootstrap_state_ below).
    enum class SnapshotBootstrapState { Inactive = 0, Pending, Loading, Loaded, Fallback };
    bool IsSnapshotBootstrapPending() const {
        const auto s = snapshot_bootstrap_state_.load();
        return s == SnapshotBootstrapState::Pending || s == SnapshotBootstrapState::Loading;
    }
    // A wallet created now would record `birth_height` as its birth. On a node
    // bootstrapping from a snapshot, a birth below the snapshot base is never a
    // real birth: the selected height is still a placeholder (0 before the load,
    // or not yet advanced right after it). Such a wallet would sit below the
    // base forever, where neither the Orchard receiver check nor the snapshot
    // base origin applies, so it would never recover its coins. Callers refuse,
    // retryably, while this is true. Nodes without a snapshot bootstrap
    // (full sync, regtest, an existing datadir) are never affected.
    static bool WalletBirthPrecedesSnapshot(SnapshotBootstrapState state, uint32_t base_height,
                                            uint32_t birth_height) {
        switch (state) {
            case SnapshotBootstrapState::Pending:
            case SnapshotBootstrapState::Loading: return true;
            case SnapshotBootstrapState::Loaded: return birth_height < base_height;
            case SnapshotBootstrapState::Inactive:
            case SnapshotBootstrapState::Fallback: return false;
        }
        return true;
    }
    bool WalletBirthPrecedesSnapshot(uint32_t birth_height) const {
        // Read the base only after observing a state that is published after
        // it (Start writes path/base before Pending); Pending/Loading refuse
        // without reading it.
        const auto state = snapshot_bootstrap_state_.load();
        if (state != SnapshotBootstrapState::Loaded)
            return WalletBirthPrecedesSnapshot(state, 0, birth_height);
        return WalletBirthPrecedesSnapshot(state, snapshot_bootstrap_base_height_, birth_height);
    }
    // Drive the deferred bootstrap: load if the base hash is now on the header
    // chain; give up (→ full IBD) if headers passed the base height without it.
    // Safe no-op when no bootstrap is pending.
    void TryDeferredSnapshotBootstrap();
    // False while the best header chain has less work than Params().nMinimumChainWork.
    // No snapshot is loaded then: a chain with little work may not hand over its coins.
    bool HeadersReachMinimumWork() const;

    // Check if node services are ready (RPC, mining, wallets)
    bool AreServicesReady() const;

    // Phase 46: Snapshot-based Pruning (disk optimization after snapshot bootstrap)
    enum class PruningMode {
        Disabled,   // No pruning
        Manual,     // Manual pruning via RPC
        Auto        // Automatic pruning based on disk usage
    };

    struct PruningInfo {
        PruningMode mode;
        bool pruning_enabled;
        uint32_t pruned_height;        // Highest block that's been pruned
        uint64_t target_disk_usage_mb; // Target disk usage in MB
        uint64_t current_disk_usage_mb;// Current disk usage in MB
        uint64_t blocks_pruned;        // Number of blocks pruned
        uint64_t bytes_freed;          // Disk space freed by pruning
        bool can_prune;                // True if safe to prune now
        std::string prune_status;      // Human-readable status message
    };

    // Get current pruning status and statistics
    PruningInfo GetPruningInfo() const;
    // Manually prune blockchain up to specified height (returns blocks pruned)
    uint32_t PruneBlockchain(uint32_t target_height);
    // Check if pruning is safe (snapshot loaded + validation complete)
    bool CanPruneNow() const;
    // Enable/disable automatic pruning
    void SetPruningMode(PruningMode mode, uint64_t target_disk_mb = 10000);

    // Access to UTXO index (for legacy code compatibility)
    UTXOIndex* utxoIndex() { return utxo_index_.get(); }
    const UTXOIndex* utxoIndex() const { return utxo_index_.get(); }

    // Aliases for global shim compatibility
    UTXOIndex* getUTXOIndex() { return utxoIndex(); }
    const UTXOIndex* getUTXOIndex() const { return utxoIndex(); }

    // v0.14.0.4: Access to Utreexo accumulator (consensus-critical state)
    // Phase 2: Forest now owned by ConsensusUTXOSet
    consensus::UtreexoForest* utreexoForest() {
        return consensus_utxo_set_ ? &consensus_utxo_set_->GetForest() : nullptr;
    }
    const consensus::UtreexoForest* utreexoForest() const {
        return consensus_utxo_set_ ? &consensus_utxo_set_->GetForest() : nullptr;
    }

    // Phase 11a: Global UTXO position index for proof generation
    indexing::UTXOPositionIndex* GetUTXOPositionIndex() { return utxo_position_index_.get(); }
    const indexing::UTXOPositionIndex* GetUTXOPositionIndex() const { return utxo_position_index_.get(); }

    // Aliases for consistency
    consensus::UtreexoForest* getUtreexoForest() { return utreexoForest(); }
    const consensus::UtreexoForest* getUtreexoForest() const { return utreexoForest(); }

    // Forward commonly used methods (ONE DB: Delegate to global g_chain_manager)
    // CRITICAL FIX (Nov 7, 2025): Query ChainDB (RocksDB), not legacy blockchain_ (SQLite)
    // RocksDB is the source of truth; SQLite (ExplorerDB) is read-only analytics
    uint32_t getBlockHeight() const;

    // Value snapshot for service policy. No bare active_tip_ read and no
    // acquisition of activation_mutex_ on a networking thread.
    std::optional<uint32_t> GetPublishedTipHeight() const {
        std::lock_guard<std::mutex> lock(published_tip_mutex_);
        if (!published_tip_valid_) return std::nullopt;
        return published_tip_height_;
    }
    std::optional<uint256> GetPublishedTipHash() const {
        std::lock_guard<std::mutex> lock(published_tip_mutex_);
        if (!published_tip_valid_) return std::nullopt;
        return published_tip_hash_;
    }
    std::optional<std::string> GetPublishedTipChainwork() const {
        std::lock_guard<std::mutex> lock(published_tip_mutex_);
        if (!published_tip_valid_) return std::nullopt;
        return published_tip_chainwork_;
    }
    bool GetPublishedActiveHashAtHeight(uint32_t height, uint256& out_hash) const;

    std::string getBestBlockHash() const;

    /**
     * @brief Announce current tip to all peers (Phase G.X: Fork Resolution)
     *
     * Called after mining stops or periodically to ensure peers know about
     * our best chain. This helps resolve diverged tips after rapid block production.
     */
    void AnnounceTip();

    // Tells the peers about a tip that no accepted block announced.
    void AnnounceNewTip();

    // Block query methods (ChainDB-backed legacy compatibility helpers)
    bool hasBlock(uint32_t height) const;
    std::string getBlock(uint32_t height) const;
    bool hasBlockByHash(const uint256& hash) const;
    bool hasReadableBlockByHash(const uint256& hash) const;
    std::optional<FilePosition> getStoredBlockPosition(const uint256& hash) const;
    // #309: record a stored body's flatfile position (file/pos/size) + BLOCK_HAVE_DATA
    // in the block's existing ChainDB header metadata, so a stored-but-not-yet-
    // connected block (competing side-branch above the active tip) is recognized
    // by HasArchivalBlockBody / the import loop. An existing position is retained
    // only when it still reads back as this exact block; stale/unreadable metadata
    // is replaced by the newly verified position. Wired from the scheduler's
    // SetPersistBodyPositionCallback (invoked outside the scheduler mutex).
    // Returns false if the position could not be published.
    bool PersistStoredBodyPosition(const uint256& hash, const FilePosition& pos);
    bool hasFlatfileBlockByHash(const uint256& hash) const;
    StatusOr<Block> getBlockByHash(const uint256& hash) const;
    // Owned presentation data captured under the selected service lock. Reading
    // a stored body does not grant admission or certify current canonicality.
    struct BlockRpcSnapshot {
        BlockHeader header;
        uint32_t height;
        std::vector<uint8_t> bytes;
        std::vector<uint256> transaction_ids;
    };
    StatusOr<BlockRpcSnapshot> getBlockRpcSnapshot(const uint256& hash) const;
    // One selected canonical observation. Missing source/body is an error, not
    // evidence of inclusion or absence. This is not an unspentness certificate.
    struct CanonicalOutputInclusion {
        uint256 block_hash;
        bool included;
        // Exact body fields from the same selected observation. Confidential
        // historical outputs have no transparent amount; absence has neither.
        std::optional<uint64_t> transparent_amount;
        std::vector<uint8_t> script_pub_key;
        bool MatchesTransparent(uint64_t amount, const std::vector<uint8_t>& script) const {
            return included && transparent_amount && *transparent_amount == amount &&
                   script_pub_key == script;
        }
    };
    StatusOr<uint256> getCanonicalBlockHash(uint32_t height) const;
    // Read-only, independent validation of the selected height-zero state.
    // Verifies the compiled genesis body, every durable/live coin and forest.
    // Does not create validation markers or certify any later historical tip.
    StatusOr<uint256> getVerifiedGenesisBlockHash() const;
    // One stored block from the Orchard activation on, as its transparent
    // effects, for the wallet's rescan (storage::ChainDbWalletView). Like the
    // reader for older blocks it takes no chain lock: the rescan holds the
    // wallet, which comes after the chain in the lock order.
    std::function<bool(const uint256&, int32_t, RecoveryTailBlock&)> typedWalletBlockReader() const;
    StatusOr<CanonicalOutputInclusion> getCanonicalOutputInclusion(
        const uint256& txid, uint32_t output, uint32_t height) const;

    // One owned observation of the selected accumulator and its block. No
    // freshness field may be published when this capture is unavailable.
    struct UtreexoRpcSnapshot {
        std::vector<uint8_t> commitment;
        uint256 block_hash;
        uint32_t height{};
        uint64_t num_leaves{};
        size_t num_roots{};
        size_t compact_state_bytes{};
        bool compact{};
    };
    StatusOr<UtreexoRpcSnapshot> getUtreexoRpcSnapshot();

    // Immutable inputs for proof work after releasing selected ownership.
    // This is an as-of observation, not continued authorization or a proof.
    struct UtreexoProofInput {
        OutPoint outpoint;
        Status status;
        std::optional<Coin> coin;
        bool canonical = false;
    };
    struct UtreexoProofInputs {
        UtreexoProofInputs();
        ~UtreexoProofInputs();
        UtreexoProofInputs(UtreexoProofInputs&&) noexcept;
        UtreexoProofInputs& operator=(UtreexoProofInputs&&) noexcept;
        UtreexoProofInputs(const UtreexoProofInputs&) = delete;
        UtreexoProofInputs& operator=(const UtreexoProofInputs&) = delete;
        UtreexoRpcSnapshot snapshot;
        consensus::UtreexoForest forest;
        std::vector<UtreexoProofInput> inputs;
    private:
        friend class ChainstateService;
        // Thread-affine service lifetime, not a selected/forest lock. Proof
        // work and any coverage notification finish before shutdown drains.
        std::unique_ptr<SelectedReadUse> service_use_;
    };
    StatusOr<UtreexoProofInputs> CaptureUtreexoProofInputs(
        std::span<const OutPoint> outpoints);


    struct OrchardAnnouncementSnapshot {
        uint256 hash;
        uint32_t height;
        uint64_t event_sequence;
        uint256 event_digest;
    };
    // Owned current-tip capture, not a lasting canonicality certificate. Refuses
    // when this thread already holds the selected lock: transport callers must
    // release every outer acquisition before requesting an announcement.
    StatusOr<OrchardAnnouncementSnapshot> getOrchardAnnouncementSnapshot(
        const uint256& hash, uint32_t height) const;

    // Captures an indexed transaction from the selected canonical block under
    // the activation lock. Preserves its family and verifies ordinal and txid.
    StatusOr<MempoolTransaction> getTransactionBody(const uint256& txid) const;
    // The same transaction with its block. NotFound means the transaction is
    // not on the selected chain; any other failure means it could not be
    // read, which a caller must report as such and never as "not found".
    struct TransactionInclusion {
        MempoolTransaction body;
        uint256 block_hash;
        uint32_t height;
        uint32_t tip_height;
    };
    StatusOr<TransactionInclusion> getTransactionInclusion(const uint256& txid) const;
    struct BlockHeaderRpcSnapshot {
        BlockHeader header;
        uint32_t height;
        arith_uint256 chainwork;
        std::optional<uint32_t> index_status;
    };
    StatusOr<BlockHeaderRpcSnapshot> getBlockHeaderRpcSnapshot(const uint256& hash) const;
    // Selected-height typed read, under the service activation lock. Optional
    // Orchard builds expose a mixed body without fabricating legacy transactions.
    // Default builds return Internal (reader unavailable). Not admission.
    StatusOr<std::shared_ptr<const RuntimeBlockBody>> getRuntimeBlockByHash(const uint256& hash) const;
    // Light v2 (read-only): Orchard state point at an active-chain height and
    // range pages for phone light clients. Under the service activation lock.
    // Default builds return Internal. NotFound: height outside stored Orchard
    // history, or a block not on the active chain (chain_mismatch).
    StatusOr<OrchardStatePoint> getOrchardStatePoint(uint32_t height) const;
    StatusOr<OrchardRangePage> getOrchardRangePage(const uint256& to_hash,
        const OrchardRangeCursor& cursor, const OrchardRangeLimits& limits = {}) const;
    // Copies a bounded, checked canonical delivery page under the selected
    // writer lock. Acquire this before wallet ownership. A page is replay
    // material, not proof that a consumer has applied it or is still caught up.
    StatusOr<std::shared_ptr<const RuntimeOutboxPage>> getRuntimeDeliveryPage(
        const RuntimeOutboxCursor& after, size_t maximum_events = 32,
        size_t maximum_bytes = 16 * 1024 * 1024) const;
    // Capture one fixed retained prefix, copying each bounded page under a
    // separate selected lock. Build immutable account branch views after all
    // pages are owned, with no selected lock held during proof verification.
    // Refuse caller-held selected locks. Acquire before wallet ownership.
    // Explicit limits/missing origin material
    // refuse; this is not baseline certification or all-consumer readiness.
    StatusOr<std::shared_ptr<const RuntimeAccountReplay>> getRuntimeAccountReplay() const;
    // Observational counters for the retained phone replay: full prefix builds
    // versus tail-only extensions. No authority; diagnostics and tests only.
    std::pair<uint64_t,uint64_t> PhoneReplayCaptureCounts() const{
        return {phone_replay_full_builds_.load(),phone_replay_extensions_.load()};
    }
    // Observation only. A verified history download is followed by a separate
    // wallet replay; neither progress value grants wallet readiness. Verified
    // describes the last completed build and stays until the next build starts
    // (a later reorg does not reset it); a failed build reports Waiting.
    enum class PhoneReplayPhase : uint8_t { Waiting, Verifying, Verified };
    struct PhoneReplayProgress {
        PhoneReplayPhase phase=PhoneReplayPhase::Waiting;
        uint32_t verified=0,total=0;
    };
    PhoneReplayProgress ObservePhoneReplayProgress() const {
        std::lock_guard lock(phone_replay_progress_mutex_);
        return phone_replay_progress_;
    }
    // Full outbox material reads by getRuntimeAccountReplay (diagnostics/tests).
    uint64_t PhoneReplaySourceReads() const{return phone_replay_source_reads_.load();}
    // Full-archive replay uses the same immutable prefix/tail contract as the
    // phone reader. These counters expose full rebuilds versus tail extension.
    // While one of these is alive on a thread, a read of the full account
    // replay that finds the retained view held by another reader answers the
    // retryable Status::Invalid instead of rebuilding the replay (bounded by
    // kFullReplayWorkerRefusals). For callers that come back by themselves:
    // the runtime delivery worker.
    struct PreferReplayRetryScope {
        PreferReplayRetryScope();~PreferReplayRetryScope();
        PreferReplayRetryScope(const PreferReplayRetryScope&)=delete;
        PreferReplayRetryScope& operator=(const PreferReplayRetryScope&)=delete;
    private:
        const char* previous_caller_;
    };
    // The same for a wallet read that is asked again by whoever asked it (the
    // wallet.orchard.* reads: a page polls them). It has its own allowance
    // (kFullReplayReaderRefusals), so a polling page cannot use up the
    // delivery worker's passes and push the worker into a rebuild.
    struct ReaderReplayRetryScope {
        ReaderReplayRetryScope();~ReaderReplayRetryScope();
        ReaderReplayRetryScope(const ReaderReplayRetryScope&)=delete;
        ReaderReplayRetryScope& operator=(const ReaderReplayRetryScope&)=delete;
    private:
        const char* previous_caller_;
    };
    // Consecutive "not now" answers given while the retained view was held:
    // {to the delivery worker, to wallet reads}. Both return to zero when the
    // view is extended or rebuilt (diagnostics/tests).
    std::pair<uint32_t,uint32_t> FullReplayHeldRefusals() const{
        return {full_replay_worker_refusals_.load(),full_replay_reader_refusals_.load()};}
    void SetV3PendingReconcileHookForTest(std::function<void()> hook){test_after_v3_pending_reconcile_=std::move(hook);}
    // Test seam: the best header height the legacy reconcile compares its
    // checked tip with, in place of the header chain's. Never set in the daemon.
    void SetBestHeaderHeightForTest(std::optional<uint32_t> height){test_best_header_height_=height;}
    std::pair<uint64_t,uint64_t> FullReplayCaptureCounts() const{
        return {full_replay_full_builds_.load(),full_replay_extensions_.load()};
    }
    // Read-only archival source. No selected lock during proof work; a real
    // service-use pins DB/header lifetimes through shutdown and rechecks them.
    StatusOr<std::shared_ptr<const consensus::OrchardSnapshotSection>> captureOrchardActivationProof(
        const std::function<bool()>& cancelled);
    // Actual source lifetime owner required. Refuse outer selected/SQLite
    // ownership before capture; pin the exact wallet session at this boundary.
    // Caller retains both service lifetime owners through the later operation.
    StatusOr<std::shared_ptr<const RuntimeAccountReplay>> getRuntimeAccountReplayForWallet(
        WalletManager&,uint64_t expected_session) const;
    struct OrchardPreactivationEnrollment {
        uint32_t height;
        uint256 block_hash;
        bool already_enrolled;
    };
    // Explicit one-time recovered-wallet enrollment, not account creation or
    // current scan certification. Requires both service/wallet lifetime owners,
    // a converged fully validated pre-activation source and no retained history.
    StatusOr<OrchardPreactivationEnrollment> enrollPreactivationOrchardWallet(
        WalletManager&,uint64_t expected_session);
    StatusOr<wallet::OrchardAccount0RecoveryProgress> recoverOrchardAccount0(
        WalletManager&,uint64_t expected_session,bool restart=false);
    // On-demand below-snapshot history DATA only. Never publishes chainstate,
    // an outbox event, lifecycle flag, wallet owner or applied scan cursor.
    std::optional<p2p::OrchardPhoneHistoryTarget> PhoneHistoryTarget(bool require_request=true);
    bool HasOrchardSnapshotHistorySource();
    // Scheduling PUBLIC cached bytes only, not wallet/state authority. A warm
    // cache still passes the same proof/body/selected-target constructors.
    void RequestRetainedPhoneHistoryData(){orchard_phone_history_requested_.store(true);}
    // Implemented only by the Orchard runtime; disabled builds never create a verifier.
    std::unique_ptr<OrchardBoundaryReplay> PreparePhoneHistoryVerifier(
        std::shared_ptr<const consensus::OrchardSnapshotSection>,const p2p::OrchardPhoneHistoryTarget&);
    // Requires caller-held WalletUse and this service's WalletIndexUse, with
    // no outer selected/SQLite owner. Capture proofs first, then recheck the
    // exact canonical head under the selected lock and hold it through the
    // shared ordinary/Orchard reservation commit. No admission or relay here.
    // Missing source or unknown wallet catalog refuses; no empty fallback.
    // A payment is refused while the wallet's private accounts have not read
    // the newest block. Ask here first, before the payment takes a new change
    // address: the wallet's whole history is checked again after each new
    // address, so refused attempts that each make one keep the accounts from
    // ever catching up. True when there is no private account or its position
    // cannot be read here: the payment itself decides then.
    bool PrivateAccountsHaveReadTip(WalletManager&) const;
    SignResult signAndStageRuntimeWalletPayment(WalletManager&,
        const WalletSigningIdentity&,const UnsignedTransaction&,const PendingPaymentIntent&);
    // Ordinary RPC routing. A checked pre-activation state with no retained
    // delivery history keeps the ordinary protocol; any retained history or
    // activated state requires the shared canonical owner above. Errors never
    // select the legacy branch. Caller holds WalletUse and WalletIndexUse.
    SignResult signAndStageWalletPayment(WalletManager&,
        const WalletSigningIdentity&,const UnsignedTransaction&,const PendingPaymentIntent&);



    // Requires caller-held WalletUse and this service's WalletIndexUse, with
    // no outer selected/SQLite owner. Capture replay outside those locks, then
    // bind the exact selected live/durable coin view and canonical replay head
    // through the shared reservation COMMIT. Proving/signing happen afterward.
    std::unique_ptr<wallet::OrchardPreparedSpend> reserveRuntimeWalletShield(
        WalletManager&,uint64_t session,uint32_t account,uint64_t expected_revision,
        const std::array<uint8_t,32>& operation_id,
        std::span<const orchard::ResolvedInput>,std::span<const orchard::WalletPayment>,
        std::span<const orchard::TransparentOutput>,uint64_t fee_una);
    // Exact request retries are authenticated before new-input availability.
    // New work reserves under the selected owner; executor publication follows
    // selected-lock release. Caller retains both service lifetimes throughout.
    // Normal user-intent path. Exact stored requests precede selection; new
    // requests use checked wallet owners, selected coins and real change issuance.
    std::unique_ptr<wallet::OrchardQueuedSpend> queueRuntimeWalletShieldPayment(
        WalletManager&,uint64_t session,uint32_t account,uint64_t expected_revision,
        const std::array<uint8_t,32>& operation,std::span<const orchard::WalletPayment>,
        uint64_t fee_una,wallet::OrchardProofJobs&,
        double min_fee_rate=0.0); // A new shield whose fee is below this rate at its size refuses before anything is reserved.
    std::unique_ptr<wallet::OrchardQueuedSpend> queueRuntimeWalletShield(
        WalletManager&,uint64_t session,uint32_t account,uint64_t expected_revision,
        const std::array<uint8_t,32>& operation,std::span<const orchard::ResolvedInput>,
        std::span<const orchard::WalletPayment>,std::span<const orchard::TransparentOutput>,
        uint64_t fee_una,wallet::OrchardProofJobs&,double min_fee_rate=0.0);
    // Own proof/request, resolve selected coins, sign with exact wallet keys,
    // recheck the selected head and verify both authorizations, then retain
    // Ready in a checked FULL commit before returning any signed bytes. Caller
    // still requires fresh admission outside all wallet/selected owners.
    // New compact signing may return untrusted exact-current v2 input DATA for
    // SubmitProofBody; admission MUST independently recapture and verify it.
    // Explicit Ready reacquisition is only for an absent compact pool entry.
    // Existing missing/stale/invalid proof DATA still refuses. It authenticates
    // the same durable signed intent, never reselects inputs or reproves it.
    std::vector<uint8_t> finalizeRuntimeWalletShield(
        WalletManager&,uint64_t session,uint32_t account,const std::array<uint8_t,32>& operation,
        std::span<const orchard::ResolvedInput>,std::span<const orchard::WalletPayment>,
        std::span<const orchard::TransparentOutput>,uint64_t fee_una,wallet::OrchardProofJobs&,
        std::vector<uint8_t>* current_input_proof=nullptr,bool reacquire_input_proofs=false,
        double min_fee_rate=0.0); // A not-yet-signed shield below this rate refuses before Ready.



    // Caller owns this service's exact WalletIndexUse and wallet lifetime, and
    // holds no wallet lease or selected-chain lock. Null success means this
    // source has no canonical wallet log to resume. A nonnull result reports
    // an earned captured prefix, never lasting readiness or global inventory.
    StatusOr<std::shared_ptr<const RuntimeEnrolledWalletRecoveryResult>>
        resumeRuntimeWalletRecoveryIfNeeded(WalletManager&, UTXOIndex&, uint64_t expected_session = 0,
            size_t legacy_material_limit_bytes = 128*1024*1024);
    // v8.2.4 (#939): a wallet restored from its seed (wallet.restore marks
    // it) recovers Orchard account 0 without a manual RPC. Advances the
    // bounded, resumable recovery once while the wallet is unlocked and
    // clears the mark when it completes. Best effort: a refusal only retries
    // on the next pass. Caller holds the wallet-index use and no lease/lock.
    // True if blocks are left that the next pass can take at once.
    bool continueRestoredOrchardAccount0(WalletManager&, uint64_t expected_session);
    // Private accounts that come from another copy of the chain (a new
    // download, a copied wallet) are read again, once this node is in sync and
    // the wallet is unlocked. Returns how many; nothing means "not now". Same
    // caller as above, after a refused pass. Throws if the reading failed.
    std::optional<size_t> rescanOtherRecordOrchardAccounts(WalletManager&, uint64_t expected_session);
    // The v2 worker body; the public entry adds the restored-wallet step.
    StatusOr<std::shared_ptr<const RuntimeEnrolledWalletRecoveryResult>>
        resumeRuntimeWalletRecoveryIfNeededImpl(WalletManager&, UTXOIndex&, uint64_t expected_session,
            size_t legacy_material_limit_bytes);
    // Full-archive v3 has a metadata-only index and no legacy wallet worker.
    // Enrolls one authenticated named wallet, restores its transparent history
    // from a checked source prefix, then resumes both owner-scoped stores.
    // A captured prefix is progress only; it is not whole-wallet readiness.
    // advanced_partial is set only when this call durably advanced a bounded
    // ordinary or Orchard prefix but did not complete the captured head.
    StatusOr<std::shared_ptr<const RuntimeEnrolledWalletRecoveryResult>>
        resumeRuntimeWalletRecoveryV3IfNeeded(WalletManager&, UTXOIndex& metadata_index,
            uint64_t expected_session = 0, size_t material_limit_bytes = 128*1024*1024,
            size_t orchard_events_per_pass = 0, bool* advanced_partial = nullptr);
    // Distinct automatic Orchard-only delivery for the authenticated completed
    // imported owner. Null success means NOT this source composition; failure
    // never falls back to mixed replay or earns missing transparent baselines.
    StatusOr<std::shared_ptr<const RuntimeOrchardCatalogRecoveryResult>>
        resumeRuntimeImportedOrchardRecovery(WalletManager&,UTXOIndex&,uint64_t expected_session);
    // The private accounts of a wallet whose public coins this node can never
    // prove: it started from a snapshot, and the wallet is older or came from
    // its words. They follow the blocks on their own. Null means NOT this
    // composition; the public side stays refused.
    StatusOr<std::shared_ptr<const RuntimeOrchardCatalogRecoveryResult>>
        resumeRuntimeSnapshotOrchardDelivery(WalletManager&,UTXOIndex&,uint64_t expected_session);
    // Null ONLY for another source composition or BOTH absent baselines.
    // Every failed/partial/invalid mixed attempt remains closed, never fallback.
    StatusOr<std::shared_ptr<const RuntimeImportedMixedRecoveryResult>>
        resumeRuntimeImportedMixedRecovery(WalletManager&,UTXOIndex&,uint64_t expected_session,
            size_t material_limit_bytes = kWalletRecoveryMaterialLimitBytes);
    // Observation-only readmission fence at the genuinely empty activation
    // parent. Restores/rechecks every declared encrypted owner under the current
    // source; does not adopt transparent receipts or manufacture delivery.
    Status checkRuntimeEmptyParentWallet(WalletManager&, uint64_t expected_session);

    // Reconcile one retained reorg intent with actual committed disconnects,
    // then revalidate its non-coinbase bodies through the current real pool.
    // Refuses outer selected ownership. No plan deletion, acknowledgment,
    // relay or promise of continuing pool membership. A partial pool prefix
    // may remain after operational failure; retained source remains retryable.
    // Once per tip: lets the pool drop private payments that no block can take.
    void reviewPendingOrchard();
    // Takes these transactions, and all that spend from them, out of the pool.
    void dropPendingTransactions(const std::vector<uint256>& txids);
    StatusOr<std::shared_ptr<const RuntimeReorgReadmission>> readmitRuntimeReorg(
        const RuntimeOutboxCursor& after, size_t maximum_blocks = 2048,
        size_t maximum_bytes = 64 * 1024 * 1024, uint32_t settled_after_blocks = 100) const;
    // Lets go of the open wallet's deposits that spend from one of these lost
    // transactions, so that their other coins are free again. Returns the
    // signed ones. Caller holds the wallet and wallet-index use and no lease.
    std::vector<uint256> releaseLostDeposits(WalletManager&, uint64_t expected_session,
        const std::set<std::string>& lost) const;

    // Checked outbox-origin facts for the ordinary and optional index domains.
    // Captures wallet identity briefly, releases it before all chain reads,
    // independently replays one actual body at a time and rechecks both domains.
    // No baseline adoption, pending/send policy, account discovery or readiness.
    StatusOr<std::shared_ptr<const RuntimeWalletOriginProjection>> getRuntimeWalletOrigin(
        WalletManager&,uint64_t expected_session,UTXOIndex* index = nullptr,bool existing_identity_only = false) const;
    // Caller holds WalletUse and this service's exact WalletIndexUse, with no
    // outer selected/SQLite owner. Covers the captured script union from
    // genesis through the exact runtime head, including disconnect/reconnect.
    // Read-only source material: does not replace invalidated store receipts.
    StatusOr<std::shared_ptr<const RuntimeWalletCoverageProjection>> getRuntimeWalletCoverage(
        WalletManager&,uint64_t expected_session,UTXOIndex&,
        size_t material_limit_bytes = kWalletRecoveryMaterialLimitBytes) const;
    // Full archival v3 capture owns no legacy index coin/script map. The
    // metadata handle only authenticates the selected owner; source bytes are
    // replayed from the verified chain at a retained outbox prefix. New tip
    // extensions may follow that prefix, but a reorg of it is refused.
    StatusOr<std::shared_ptr<const RuntimeWalletCoverageProjection>> getRuntimeWalletCoverageV3(
        WalletManager&,uint64_t expected_session,UTXOIndex& metadata_index,
        size_t material_limit_bytes = 128*1024*1024) const;
    // Recheck exact selected source and authenticate wallet owners/rows before
    // index-first and ordinary-second baseline commits. Not account catch-up
    // or all-consumer readiness; caller must complete normal recovery after it.
    Status reconcileRuntimeWalletCoverage(WalletManager&,UTXOIndex&,const RuntimeWalletCoverageProjection&) const;
    // Explicit imported-source coverage only. May request public pre-base
    // body DATA; independently replays genesis and joins the actual original
    // cohort before the existing audited index-first/FULL ordinary writer.
    // Does not promote live chain history or publish mixed balance readiness.
    StatusOr<std::shared_ptr<const RuntimeWalletCoverageProjection>> reconcileImportedRuntimeWalletCoverage(
        WalletManager&,UTXOIndex&,uint64_t expected_session);
    // Captures ordinary amounts only while the current imported source and
    // BOTH earned baseline/SQL/catalog owners are held. No network acquisition,
    // receipt installation, readiness boolean, or general coin view.
    StatusOr<std::shared_ptr<const RuntimeWalletBalanceSnapshot>> readImportedRuntimeWalletBalance(
        WalletManager&,UTXOIndex&,uint64_t expected_session,const std::string& expected_wallet);
    // Installs a compatible known-script baseline and applies actual event1 to
    // index then ordinary store. Partial commits are retryable; no readiness.
    Status adoptRuntimeWalletOrigin(WalletManager&,UTXOIndex&,const RuntimeWalletOriginProjection&) const;

    uint64_t getLegacyBodyFallbackReadCount() const;
    uint64_t getLegacyUndoFallbackReadCount() const;
    bool strictArchivalReadsEnabled() const;

    // ========================================================================
    // Phase C.1: P2P Block Relay Integration
    // Connect P2P layer to consensus layer (BlockAcceptor)
    // ========================================================================

    /**
     * @brief Process incoming block from P2P network (hex format)
     *
     * Called by the active P2P message router when a BLOCK message is received from a peer.
     * Validates the block using BlockAcceptor, and broadcasts to other peers if accepted.
     *
     * @param blockHex Hex-encoded block data
     * @param peer_id Identifier of the peer that sent the block
     * @return true if block was accepted, false if rejected
     */
    bool ProcessIncomingBlockHex(const std::string& blockHex, const std::string& peer_id);
    // The ordered CSN worker may receive ingress acceptance without active-tip
    // connection. Permit a corrected same-hash body to reach ingress again.
    void ForgetCompletedBlockForRetry(const uint256& hash);
    // Dispatches CSN body retries after the activation lock has been released.
    void DispatchQueuedCsnBodyRefetches();

    /**
     * @brief Process incoming block from P2P network (Block struct)
     *
     * Called by the active P2P message router when a BLOCK message is received from a peer.
     * Validates the block using BlockAcceptor, and broadcasts to other peers if accepted.
     *
     * @param block The block to process
     * @param peer_id Identifier of the peer that sent the block
     * @return true if block was accepted, false if rejected
     */
    bool ProcessIncomingBlock(const Block& block, const std::string& peer_id);

    /**
     * @brief Process a stored block and return classified connection result.
     *
     * Used by BlockDownloadScheduler drain loop to decide deterministic recovery:
     * - request parent vs wait vs retry vs mark invalid.
     */
    consensus::ConnectBlockResult ProcessIncomingStoredBlock(const Block& block, const std::string& source);

    /**
     * @brief Broadcast new block to P2P network
     *
     * Sends INV message to all connected peers announcing a new block.
     * Called after successfully accepting a block (either mined locally or received from peer).
     *
     * @param block_hash Hash of the block to broadcast
     */
    void BroadcastNewBlock(const std::string& block_hash);

    /**
     * @brief Check if a block was explicitly requested by RequestBlocks()
     * Used by the P1 reorg fix to bypass the IBD guard for fork blocks.
     */
    bool IsBlockInFlight(const std::string& block_hash) const;

    /**
     * Record which peer announced which headers so branch body requests can be
     * sent back to peers that actually advertised them.
     */
    void RecordHeaderAnnouncements(const std::string& peer_addr,
                                   const std::vector<BlockHeader>& headers);

    // Separate historical-proof repair transport: does not touch the normal
    // block scheduler or advance the live forest on the receive thread.
    bool QueueReplayMetadataResponse(const std::string& peer, const uint256& hash,
        uint32_t height, const consensus::BlockUtreexoData& proof,
        const consensus::UtreexoHash& root_after);
    // True when it brought more work and there is more to connect at once.
    bool PumpReplayMetadataRecovery();

    // Serialize sidecar publication with repair's read/compare/write. If both
    // locks are needed, acquire activation_mutex_ first; release this lock
    // before entering block-index or chain-activation operations.
    std::unique_lock<std::mutex> LockCsnReplayRecords() {
        return std::unique_lock<std::mutex>(csn_replay_records_mutex_);
    }

    /**
     * Handle NOTFOUND response from a peer.
     * Clears only the matching block in-flight requests assigned to that peer.
     */
    void HandleNotFoundFromPeer(const std::string& peer_addr,
                                const std::vector<uint8_t>& payload);

    /**
     * @brief Set P2P service for block broadcasting
     * Called during daemon startup to wire services together
     *
     * @param p2p_service P2P service for network broadcasting
     */
    void setP2PService(std::shared_ptr<class P2PService> p2p_service);

    /**
     * @brief Set BlockRelayManager for Phase G.2 block announcements
     * Called during daemon startup to wire block relay
     *
     * @param block_relay BlockRelayManager for announcing blocks
     */
    void setBlockRelayManager(std::shared_ptr<class BlockRelayManager> block_relay);

    /**
     * @brief Set HeaderChainSelector for header chain tracking
     * When blocks are connected, their headers are added to keep header chain in sync
     */
    void setHeaderChainSelector(std::shared_ptr<dinero::consensus::HeaderChainSelector> header_chain);
    // Startup-only restoration from this service's independently reconstructed
    // selected history. Retains store lifetime and rechecks selection before
    // binding; all header validation runs outside the selected-chain lock.
    std::shared_ptr<dinero::consensus::HeaderChainSelector> RestoreCompactHeaderSelector(
        std::shared_ptr<dinero::consensus::HeaderStore> store);


    /**
     * @brief Set ChainOracleClient for Phase 9.2 Lightning event forwarding
     * Called during daemon startup if lightningd is enabled
     *
     * @param oracle Chain oracle client for forwarding block events to lightningd
     */
    void setChainOracleClient(std::unique_ptr<ipc::ChainOracleClient> oracle);

    /**
     * @brief Set TimeOracleClient for Phase 9.2 Lightning block height tracking
     * Called during daemon startup if lightningd is enabled
     *
     * @param oracle Time oracle client for forwarding block height updates to lightningd
     */
    void setTimeOracleClient(std::unique_ptr<ipc::TimeOracleClient> oracle);

    /**
     * @brief Set TransactionOracleClient for Phase 9.2 Lightning TX confirmation tracking
     * Called during daemon startup if lightningd is enabled
     *
     * Phase 9.3: Now accepts shared_ptr (shared with WatchRegistrationServer)
     *
     * @param oracle Transaction oracle client for forwarding TX confirmations to lightningd
     */
    void setTransactionOracleClient(std::shared_ptr<ipc::TransactionOracleClient> oracle);

    /**
     * @brief Set BridgeNode for Phase P.2 Utreexo proof caching
     * Called during daemon startup to enable proof pre-caching at connect time
     *
     * @param node BridgeNode instance for generating and caching Utreexo proofs
     */
    void setBridgeNode(std::shared_ptr<network::BridgeNode> node);

    /**
     * @brief Get wired BridgeNode (if proof serving is enabled)
     */
    std::shared_ptr<network::BridgeNode> GetBridgeNode() const { return bridge_node_; }

    /**
     * @brief Set ProofGossipManager for tip-proof prewarm hooks.
     *
     * When connected, freshly generated block proofs are prewarmed into the
     * gossip recent-cache during ConnectTip().
     */
    void setProofGossipManager(std::shared_ptr<consensus::ProofGossipManager> manager);

    /**
     * @brief Get wired ProofGossipManager (if gossip is enabled)
     */
    std::shared_ptr<consensus::ProofGossipManager> GetProofGossipManager() const {
        return proof_gossip_manager_;
    }

    // ========================================================================
    // Phase C.1.5: P2P Message Handlers
    // Handle incoming P2P protocol messages for block relay
    // ========================================================================

    /**
     * @brief Handle INV message (inventory announcement)
     * Requests blocks via GETDATA if we don't have them
     *
     * @param peer_addr Peer address that sent the INV
     * @param msg P2P message containing inventory hashes
     */
    void OnInv(const std::string& peer_addr, const P2PMessage& msg);

    /**
     * @brief Handle GETDATA message (data request)
     * Sends requested blocks to peer
     *
     * @param peer_addr Peer address requesting data
     * @param msg P2P message containing requested hashes
     */
    void OnGetData(const std::string& peer_addr, const P2PMessage& msg);

    // ========================================================================
    // Phase C.3: Headers-First Sync
    // Efficient blockchain synchronization via header announcements
    // ========================================================================

    /**
     * @brief Generate block locator for GETHEADERS request
     *
     * Creates a list of block hashes using exponential backoff algorithm.
     * Used to help peers find common ancestor efficiently.
     *
     * Algorithm (Bitcoin-standard):
     * - Start at best block
     * - Add hashes at heights: best, best-1, best-2, ..., best-9
     * - Then exponential backoff: best-13, best-21, best-37, ...
     * - Always include genesis hash
     *
     * @return Vector of block hashes as uint256 (most recent first, genesis last)
     *         Phase M.0: Returns uint256, convert to hex at P2P/RPC boundary
     */
    std::vector<uint256> GenerateBlockLocator();

    /**
     * @brief Handle GETHEADERS message (header request)
     * Sends header chain to peer based on their block locator
     *
     * @param peer_addr Peer address requesting headers
     * @param msg P2P message containing block locator
     */
    void OnGetHeaders(const std::string& peer_addr, const P2PMessage& msg);

    /**
     * @brief Handle HEADERS message (header announcement)
     * Validates headers and requests missing blocks
     *
     * @param peer_addr Peer address sending headers
     * @param msg P2P message containing headers
     */
    void OnHeaders(const std::string& peer_addr, const P2PMessage& msg);

    // ========================================================================
    // Phase 3D: Wallet notification registry
    // Event-driven wallet updates from blockchain
    // ========================================================================

    /**
     * @brief Register a wallet notifier to receive blockchain events
     *
     * Registered wallets will automatically receive notifications when:
     * - Blocks are connected to the active chain
     * - Blocks are disconnected during reorgs
     * - Transactions enter the mempool
     *
     * @param notifier Pointer to WalletNotifier implementation (must outlive service)
     */
    void registerWalletNotifier(WalletNotifier* notifier);

    /**
     * @brief Unregister a wallet notifier
     * @param notifier Pointer to previously registered notifier
     */
    void unregisterWalletNotifier(WalletNotifier* notifier);

    /**
     * @brief Notify all registered wallets of a connected block
     * @param block The block that was connected
     * @param height The height of the block
     */
    void notifyBlockConnected(const Block& block, uint32_t height);

    /**
     * @brief Notify all registered wallets of a disconnected block
     * @param block The block that was disconnected
     * @param height The height of the block
     */
    void notifyBlockDisconnected(const Block& block, uint32_t height);

    /**
     * @brief Read the stored UndoRecord for a block from archival
     * flatfile storage. Public so BlockAcceptor can reach the
     * archival-mode undo data that ChainDB::getUndo() doesn't
     * see when legacy shadow writes are disabled.
     *
     * @param hash Block hash to read undo for.
     * @return UndoRecord on success; NotFound / IOError on failure.
     */
    StatusOr<UndoRecord> ReadStoredUndoPublic(const uint256& hash) const {
        return ReadStoredUndo(hash);
    }

    // #585/#588 test seams. RealignShieldedStateToActiveTipAfterHeal() is
    // private and only reachable in production from the ActivateBestChain
    // self-heal path (a misaligned consensus_utxo_set_, impractical to stage in
    // a focused unit test). These thin forwarders let the regression test drive
    // the realign directly with a synthetically-staged "marker ahead of active
    // tip" desync — same pattern as ReadStoredUndoPublic above. The frontier
    // path is otherwise only assigned inside Init(DaemonContext&); the setter
    // lets PersistShieldedState() succeed so the rewind reaches its marker
    // persist (the assertion under test). Test-only — not called in production.
    // Reproduce a failed ConnectTip read without activating a synthetic chain.
    void MarkBlockBodyUnreadableForTesting(const uint256& hash) {
        unreadable_blocks_.mark(hash);
    }
    void RealignShieldedStateToActiveTipAfterHealForTesting() {
        RealignShieldedStateToActiveTipAfterHeal();
    }
    void SetShieldedFrontierPathForTesting(const std::filesystem::path& p) {
        shielded_frontier_path_ = p;
    }

    // #274: stateless ConnectBlock cannot populate BlockUndo.spent_coins (no UTXO
    // set), so ConnectTip reconstructs the spent list from ChainDB coin rows —
    // the only source carrying full fidelity (height + coinbase flag, which
    // utreexo proofs do not commit to). Must run BEFORE the unified batch stages
    // the deleteCoin calls, while the rows still exist. Same-block spends fall
    // back to the block body (rows not yet written). Any other miss is fatal to
    // the connect: a short undo would make the tip undisconnectable.
    Status ReconstructSpentCoinsFromChainDb(const Block& block,
                                            uint32_t height,
                                            std::vector<dinero::SpentCoin>& out_spent,
                                            std::string& out_error) const;

    /**
     * Serialize block ingress with activation, reorg, and AssumeUTXO promotion.
     *
     * BlockAcceptor performs tip classification and reads the live consensus
     * forest before it calls ActivateBestChain.  Those reads must share the
     * same lock as promotion; otherwise it can observe the old ChainDB tip and
     * the newly promoted forest in one acceptance attempt.  The mutex is
     * recursive because acceptance calls ActivateBestChain before returning.
     */
    std::unique_lock<AnnotatedRecursiveMutex> AcquireBlockIngressActivationLock() {
        return std::unique_lock<AnnotatedRecursiveMutex>(activation_mutex_);
    }

    // nullopt preserves the historical route below the configured activation.
    // Selected-tip extensions and exact canonical retries have full validation.
    // Side bodies use their own header ancestry and return STORED_NOT_VALIDATED
    // until canonical application; active-tip coins never validate other parents.
    std::optional<BlockAcceptResult> TryAcceptOrchardBlockFromRPC(const std::string& hex);
    // The answer to a block whose header is new to this node and does not pass
    // the header rules. The header alone decides it, before the body is read.
    // nullopt: nothing speaks against it yet, or this node cannot tell.
    std::optional<BlockAcceptResult> RefuseNewOrchardHeader(const BlockHeader& header, uint32_t height);

    // Verify one Orchard-funded wallet envelope against the actual selected
    // persisted/live/validated state under activation ownership. Caller holds
    // the service lifetime and no wallet SQLite/key owner. This is not pool
    // admission: after durable Ready, SubmitBody must recheck the current chain
    // and all pending conflicts/resources before any relay.
    std::shared_ptr<const consensus::VerifiedOrchardAuthorizations> AuthorizeOrchardWalletTransaction(
        const orchard::TransactionEnvelope&,const orchard::SigningDomain&,uint32_t activation);

    // Captures the submitted extension and verifies owned proof inputs before
    // acquiring the final selected lock for recheck and persistence. Historical
    // boundary preparation also occurs before that final lock. Nested ingress
    // borrows the same immutable preparation and refuses an unprepared fallback. Release
    // the owner before relay/notification callbacks outside canonical writes.
    // Routing policy only: caller mode must match a live full or reconstructed
    // compact storage owner. No chain lock remains held when this returns;
    // canonical tasks still prepare and validate their exact block separately.
    bool MatchesOrchardNetworkStorageMode(bool stateless);
    // Refused Orchard blocks and damaged copies (memory only, own leaf lock).
    // The network code asks it before it stores or submits a delivered copy.
    OrchardRefusedBlocks& OrchardRefusals() { return refused_orchard_blocks_; }
    // This block, or a block it builds on, was found invalid.
    bool IsOnRefusedOrchardBranch(const uint256& hash) const;
    // Scheduling predicate only, not conversion/owner authority. Header
    // selection and burial are checked separately by the catalog client.
    bool NeedsOrchardActivationCatalog();
    // A brand-new store holds no shielded frontier/anchors or forest tip until
    // its first block connects, so the storage upgrade cannot migrate it. At
    // genesis, write them from this service's own state with the same writers
    // block connect uses. No-op unless the active tip is genesis.
    bool PersistGenesisStorageRecords();

    class BlockIngressUse final {
    public:
        ~BlockIngressUse();
        BlockIngressUse(const BlockIngressUse&)=delete;
        BlockIngressUse& operator=(const BlockIngressUse&)=delete;
    private:
        friend class ChainstateService;
        struct State;
        explicit BlockIngressUse(std::shared_ptr<ChainstateService>,const std::string*);
        const std::unique_ptr<State> state_;
    };
    [[nodiscard]] static std::unique_ptr<BlockIngressUse> AcquireBlockIngressUse(
        std::shared_ptr<ChainstateService>,const std::string* submitted_hex=nullptr);

    static std::unique_ptr<MempoolChainstateReadGuard> AcquireMempoolChainstateRead(
        std::shared_ptr<ChainstateService>);
    static std::unique_ptr<MiningChainstateReadGuard> AcquireMiningReadGuard(
        std::shared_ptr<ChainstateService> owner);

private:
    // One recoverOrchardAccount0 pass. Lets OrchardAccountDelivery::CatalogChanged
    // through so the caller can retry it; every other failure is a Status.
    StatusOr<wallet::OrchardAccount0RecoveryProgress> recoverOrchardAccount0Once(
        WalletManager&,uint64_t expected_session,bool restart);
    // Refill the full-node coin cache only after restoring the selected forest
    // and exact snapshot lifecycle. Frozen rows alone do not authorize a spend.
    bool RestoreStatefulSnapshotCoinCache(std::string& error);
    friend class DaemonApp;
    std::shared_ptr<ChainDB> StageCompletedActivationRoot(const daemon::DatadirGuard&);
    // Startup-only reconstruction. The caller owns the datadir and has not
    // started any writer or consumer. Success initializes storage authority;
    // it does not publish an active tip or open service admission.
    bool InitCompactStorage();
    // Starts this service from its reconstructed compact owner. DaemonApp
    // orchestration and consumer recovery remain separate readiness gates.
    bool StartCompactStorage();
    struct CompactStartupState;
    struct OrchardSnapshotStartupState;
    // Internal fixed-prefix capture only. All live/durable/profile guards and
    // the selected lock are shared with the public current-head page reader.
    StatusOr<std::shared_ptr<const RuntimeOutboxPage>> getRuntimeDeliveryPageAtPrefix(
        const std::optional<RuntimeOutboxCursor>& captured_head,
        const RuntimeOutboxCursor& after,size_t maximum_events,size_t maximum_bytes) const;
    bool AuditSelectedOrchardTipUnderLock(std::string* reason) const;
    // The audit above costs seconds (it stages and abandons a full disconnect
    // of the tip on the live forest) and ran five times for every accepted
    // block, under the selected lock. Its verdict depends only on the selected
    // tip, the durable store and the restored coin state. A PASS is therefore
    // remembered with everything that can change it, and the audit is skipped
    // only while all of it is unchanged: the same tip entry and its index
    // fields, the store's open generation and RocksDB write sequence (every
    // write to any column advances it), the UTXO set's best block and height,
    // the forest's leaf count and every root slot, and safe mode off. Any
    // difference, any doubt (fence unavailable), a failed audit, compact
    // storage and the snapshot-base audit all run the real audit. Nothing is
    // remembered across a restart. Guarded by activation_mutex_.
    struct SelectedTipAuditPass {
        const CBlockIndex* tip=nullptr;
        uint256 hash;
        uint32_t height=0;
        uint32_t status=0,file_number=0,data_pos=0,data_size=0,undo_file=0,undo_pos=0,undo_size=0;
        std::pair<uint64_t,uint64_t> store_fence{0,0};
        uint256 utxo_best;
        uint32_t utxo_height=0;
        uint64_t forest_leaves=0;
        std::vector<std::optional<consensus::UtreexoHash>> forest_roots;
        bool operator==(const SelectedTipAuditPass&) const=default;
    };
    std::optional<SelectedTipAuditPass> CurrentSelectedTipAuditKeyUnderLock() const;
    mutable std::optional<SelectedTipAuditPass> selected_tip_audit_pass_;
    mutable std::atomic<uint64_t> selected_tip_audits_run_{0};
    mutable std::atomic<uint64_t> selected_tip_audits_reused_{0};
public:
    // How many selected-tip audits ran in full, and how many reused a pass.
    std::pair<uint64_t,uint64_t> SelectedTipAuditCounts() const {
        return {selected_tip_audits_run_.load(),selected_tip_audits_reused_.load()};
    }
private:
    // Recheck a reconstructed activation parent without publishing it.
    bool AuditCompactBoundaryUnderLock(const CBlockIndex&,std::string* reason) const;
    bool AuditHistoricalCompactTipUnderLock(const CBlockIndex&,std::string* reason) const;
    friend struct CompactBoundaryAuditTestAccess;
    const consensus::ValidatedOrchardBlock* DetachedOrchardBlockUnderLock(
        uint32_t height,const uint256& hash) const;
    friend class PreparedOrchardParent;
    StatusOr<UtreexoRpcSnapshot> UtreexoRpcSnapshotUnderLock();

    struct CompactStartupReadUse;
    struct ParentPreparationScope;
    // One completed immutable boundary proof per service/profile/parent. This
    // mutex is acquired only outside the selected-chain lock.
    struct BoundaryParentCache;
    enum class BoundaryWait { NoWait, Mining, Producer };
    std::unique_ptr<PreparedOrchardParent> PrepareSelectedOrchardParentImpl(
        bool prepare_catalog, BoundaryWait wait);
    std::timed_mutex boundary_parent_cache_mutex_;
    std::unique_ptr<BoundaryParentCache> boundary_parent_cache_;
    // Completed activation-parent proof material reused by post-activation
    // branch preparations (reorgs). Held only briefly; never across a replay.
    struct ActivationParentCache;
    std::mutex activation_parent_cache_mutex_;
    std::unique_ptr<ActivationParentCache> activation_parent_cache_;
    std::atomic<uint64_t> activation_parent_cache_hits_{0};
    std::atomic<uint64_t> activation_parent_replays_{0};
    bool HasActivationParentCache();
    void ResetActivationParentCache();
    struct PreparedOrchardExtension;
    struct PreparedOrchardInverse;
    std::unique_ptr<PreparedOrchardInverse> CaptureOrchardInverseUnderLock();
    std::unique_ptr<PreparedOrchardInverse> CaptureOrchardInverseForIndexUnderLock(
        const CBlockIndex&,std::unique_ptr<SelectedReadUse>,const CompactStartupReadUse*);
    const consensus::ValidatedOrchardBlock& BindOrchardInverseForIndexUnderLock(
        PreparedOrchardInverse&,CBlockIndex&) const;
    bool CompleteOrchardInverse(PreparedOrchardInverse&);
    std::unique_ptr<PreparedOrchardInverse> PrepareSelectedOrchardInverse();
    const consensus::ValidatedOrchardBlock& BindOrchardInverseUnderLock(
        PreparedOrchardInverse&) const;
    std::unique_ptr<PreparedOrchardExtension> CaptureOrchardExtensionUnderLock(const std::string&);
    bool CompleteOrchardExtension(PreparedOrchardExtension&);
    std::unique_ptr<PreparedOrchardExtension> PrepareOrchardExtension(
        const std::string&,const PreparedOrchardParent*);
    const consensus::ValidatedOrchardBlock& BindOrchardExtensionUnderLock(
        PreparedOrchardExtension&,const OrchardBlockCandidate&);

    // Complete private representation permits internal phased ownership;
    // construction/destruction remain out of line with PreparedOrchardParent.
    using OrchardIndexBeforeImage=std::tuple<uint256,uint256,uint256,uint32_t,uint32_t,uint256,uint64_t,
            uint32_t,uint32_t,std::string,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t>;
    // Separate authority for a branch strictly below activation parent.
    // Public type visibility here is only for internal phased lifetime; the
    // service alone captures and completes the opaque private state.
    struct PreparedHistoricalBranch {
        struct State;
        explicit PreparedHistoricalBranch(std::unique_ptr<State>);
        ~PreparedHistoricalBranch();
        const PreparedHistoricalCatalogRange& Range() const;
        std::unique_ptr<State> state;
    };
    std::unique_ptr<PreparedHistoricalBranch> CaptureHistoricalBranchUnderLock(CBlockIndex*,CBlockIndex*);
    bool CompleteHistoricalBranch(PreparedHistoricalBranch&);
    std::pair<const PreparedHistoricalCatalogRange*,const PreparedOrchardCatalog*> HistoricalEdgeProofUnderLock(bool connecting) const;
    bool DispatchHistoricalCompactTip(CBlockIndex*,bool connecting,std::string* error);
    bool ApplyHistoricalCompactTip(CBlockIndex*,const PreparedHistoricalCatalogRange&,
        const PreparedOrchardCatalog*,bool connecting,std::string* error);
    bool BindHistoricalBranchUnderLock(const PreparedHistoricalBranch&,CBlockIndex*,CBlockIndex*) const;
    friend struct HistoricalBranchPreparationTestAccess;
    struct PreparedOrchardOutgoing {
        std::unique_ptr<PreparedOrchardParent> parent;
        std::unique_ptr<PreparedHistoricalBranch> historical;
        // Exact selected path at capture; fork is retained for the final audit.
        std::vector<OrchardIndexBeforeImage> path;
        uint256 fork_hash;
        uint32_t fork_height=0;
        std::optional<OrchardIndexBeforeImage> historical_fork;
        consensus::GenerationRead generation;
    };
    std::unique_ptr<PreparedOrchardOutgoing> CaptureOrchardOutgoingUnderLock(
        const std::vector<CBlockIndex*>&,CBlockIndex*);
    bool CompleteOrchardOutgoing(PreparedOrchardOutgoing&);
    bool BindOrchardOutgoingUnderLock(const PreparedOrchardOutgoing&,
        const std::vector<CBlockIndex*>&,CBlockIndex*) const;
    friend struct OrchardOutgoingHandoffTestAccess;
    friend struct OrchardCompactTransitionTestAccess;
    bool CheckCompactTransitionUnderLock(const std::vector<CBlockIndex*>&,
        const std::vector<CBlockIndex*>&);
    bool InvalidateBlockPass(const uint256&,std::string&,const PreparedOrchardOutgoing*,bool choose_next_chain);
    struct ActivationParentPlan {
        using Entry=OrchardIndexBeforeImage;
        static Entry Capture(const CBlockIndex&);
        struct Snapshot {
            std::optional<Entry> active,fork;
            Entry best;
            std::vector<Entry> disconnects,connects;
            consensus::GenerationRead generation;
            bool operator==(const Snapshot&) const;
        };
        ActivationParentPlan();
        ~ActivationParentPlan();
        Snapshot snapshot;
        std::unique_ptr<PreparedHistoricalBranch> historical;
        std::unique_ptr<PreparedOrchardParent> parent;
        std::unique_ptr<PreparedOrchardOutgoing> outgoing;
        std::unique_ptr<PreparedOrchardExtension> extension;
        std::string extension_wire;
        // The queued branch tip this plan works towards.
        uint256 candidate;
    };
    // After a plan could not be completed: refuse the invalid block, throw away
    // the damaged copy or let the candidate cool down. True when it is worth
    // looking for the next best candidate right away.
    bool SettleFailedActivationPlan(const ActivationParentPlan&);
    // Test access only: split capture, detached completion and exact rebind so
    // a candidate can be staged deterministically between the proof and the
    // commit without adding a callback to the production replay hot loop.
    friend struct OrchardActivationParentTestAccess;
    // Retains startup lifetime without opening ordinary read admission. Proof
    // work runs outside the activation lock; binding never publishes a tip.
    struct PreparedCompactStartupAudit {
        explicit PreparedCompactStartupAudit(std::unique_ptr<CompactStartupReadUse>);
        ~PreparedCompactStartupAudit();
        const std::unique_ptr<CompactStartupReadUse> use;
        CBlockIndex* tip=nullptr;
        ActivationParentPlan::Entry before;
        std::unique_ptr<PreparedOrchardInverse> inverse;
        bool boundary=false;
        bool snapshot_base=false;
        std::string historical_selected; // Exact independently restored DNHCS01 before-image.
        RuntimeOutboxCursor delivery_origin,delivery_head;
    };
    std::unique_ptr<PreparedCompactStartupAudit> PrepareCompactStartupAudit();
    bool BindCompactStartupAuditUnderLock(PreparedCompactStartupAudit&) const;
    bool CheckCompactStartupDeliveryUnderLock(PreparedCompactStartupAudit&,bool capture) const;
    friend struct CompactStartupAuditTestAccess;
    bool CompleteActivationParentPlan(ActivationParentPlan&);
    bool CompleteActivationParentPlanBody(ActivationParentPlan&);
    void ActivateBestChainPass(const ActivationParentPlan*,std::unique_ptr<ActivationParentPlan>&,bool,
        PreparedOrchardInverse* = nullptr);
    bool CompletePreparedOrchardParent(PreparedOrchardParent&,bool prepare_catalog=true,bool audit_canonical=false);
    bool CompletePreparedOrchardBranch(PreparedOrchardParent&,size_t historical_bytes);
    bool CompleteOrchardForkBranch(PreparedOrchardParent&);
    static bool PlanUsesForkBase(const ActivationParentPlan&);
    // Test seam: ActivateBestChain's root capture/complete/apply split, with
    // the selected inverse prepared as on a compact node, and one hook after
    // capture. Returns false when no plan was captured.
    bool ActivateBestChainSplitForTest(const std::function<void(const ActivationParentPlan&)>& after_capture,
        bool& completed,const std::function<void(const ActivationParentPlan&)>& after_complete={});
    static bool PlanHoldsForkBaseline(const ActivationParentPlan&);
    // Fork plans refused because of the node's own data, keyed by (fork,
    // best, active tip): the next plan for the same switch takes the
    // activation-parent path instead of retrying the same refusal.
    bool ForkPathRefused(const uint256& fork,const uint256& best,const uint256& active) const;
    void RecordForkPathRefusal(const uint256& fork,const uint256& best,const uint256& active);
    mutable std::mutex fork_path_refusals_mutex_;
    std::set<std::tuple<uint256,uint256,uint256>> fork_path_refusals_;
    bool BindActivationParentUnderLock(CBlockIndex*,CBlockIndex*,const std::vector<CBlockIndex*>&,
        const std::vector<CBlockIndex*>&,const ActivationParentPlan*,std::unique_ptr<ActivationParentPlan>&,
        bool,std::unique_ptr<ParentPreparationScope>&);
    struct MempoolReadGuard;
    struct MiningReadGuard;
    struct PreparedOrchardMining;
    std::shared_ptr<PreparedOrchardMining> CaptureOrchardMiningUnderLock(
        const BlockHeader&, const Transaction&, std::span<const MempoolTransaction>, uint32_t);
    void AuthorizeOrchardMiningDetached(PreparedOrchardMining&);
    void RecheckOrchardMiningUnderLock(const PreparedOrchardMining&);
    void CommitOrchardMiningUnderLock(PreparedOrchardMining&);
    void CompleteOrchardMiningDetached(PreparedOrchardMining&);
    std::shared_ptr<const OrchardMiningTemplate> BindOrchardMiningUnderLock(PreparedOrchardMining&);
    friend struct OrchardDetachedMiningTestAccess;
    struct SelectedOrchardPoolContext;
    // Imported empty-account source only, never an independently replayed
    // parent or coin view. Owns the real lifecycle pin, not a serialized seal.
    struct ImportedWalletSource;
    // Pure DATA comparison only; selected ancestry/current membership and all
    // ownership checks remain with the actual queue caller.
    static bool CheckImportedFundingCreation(const Block&,const BlockHeader&,uint32_t,
        const OutPoint&,const consensus::UTXOEntry&);
    friend struct ImportedFundingCreationTestAccess;
    StatusOr<std::unique_ptr<const ImportedWalletSource>> CaptureImportedWalletSourceUnderLock(
        const std::unique_lock<std::mutex>& snapshot, UTXOIndex&);
    struct ImportedOrchardDeliverySource;
    // Requires activation_mutex_. The full-archive admission for a legacy
    // transparent wallet: no compact, stateless, snapshot or imported base.
    bool FullArchiveV2LegacySourceUnderLock(const UTXOIndex& index);
    StatusOr<std::shared_ptr<const RuntimeWalletOriginProjection>> captureRuntimeWalletOrigin(
        WalletManager&,uint64_t,UTXOIndex*,bool existing_identity_only,bool public_history,bool& body_data_pending,
        bool retained_history = false,size_t material_limit_bytes = kWalletRecoveryMaterialLimitBytes,
        const std::optional<RuntimeOutboxCursor>& captured_head = std::nullopt,
        bool fresh_empty_prefix = false,
        const std::optional<std::pair<uint32_t,uint256>>& snapshot_base_origin = std::nullopt) const;
    // The record ends at the tip, and as far as this node knows that is the
    // tip of the network. Caller holds snapshot_load_mutex_ and activation_mutex_.
    bool RecordEndsAtSyncedTipUnderLock(const RuntimeOutboxCursor& head,const uint256& tip,uint32_t height);
    bool RecordEndsAtSyncedTip();
    // The block of the full snapshot this node started from, if its runtime
    // log begins right above it.
    std::optional<std::pair<uint32_t,uint256>> FullSnapshotLogBase() const;
    std::optional<RuntimeOrchardCatalogRecoveryResult> deliverOrchardCatalog(WalletManager&,uint64_t session,
        const RuntimeAccountReplay&,size_t max_events,const std::function<bool()>& same_source);
    // #939 phase 3: Orchard account delivery for a native-complete wallet on a
    // full-archive v3 source. Writes Orchard account state only.
    // False success means a bounded, durable Orchard prefix was applied and
    // the worker should revisit it after serving the transparent wallet.
    StatusOr<bool> resumeRuntimeOrchardDeliveryV3(WalletManager&,UTXOIndex& metadata_index,
        uint64_t session,size_t max_events);
    StatusOr<std::shared_ptr<const RuntimeWalletCoverageProjection>> captureRuntimeWalletCoverage(
        WalletManager&,uint64_t,UTXOIndex&,bool public_history,bool& body_data_pending,
        bool retained_history = false,size_t material_limit_bytes = kWalletRecoveryMaterialLimitBytes) const;
    std::unique_ptr<const ImportedOrchardDeliverySource> CaptureImportedOrchardDeliveryUnderLock(
        const std::unique_lock<std::mutex>&,UTXOIndex&,const RuntimeAccountReplay&);
    // Transport is not storage authority. This narrower pre-boundary route
    // accepts ONLY independently executed full backing, never assumed state.
    bool CheckIndependentLegacyMobileParentUnderLock() const;
    std::shared_ptr<const RuntimeAccountReplay> CaptureEmptyActivationParentReplayUnderLock();
    std::shared_ptr<const RuntimeAccountReplay> CaptureEmptyActivationParentReplay();
    // Caller owns snapshot_load_mutex_ THEN activation_mutex_. The context
    // retains its original full/explicit-proof coin authority unchanged.
    bool CheckRuntimeAccountReplayCurrentUnderLock(const RuntimeAccountReplay&,
        const SelectedOrchardPoolContext&);
    // Compact callers must enumerate every body/proof that will be queried.
    // No argument requests the general full-node view, not an empty catalog.
    std::unique_ptr<SelectedOrchardPoolContext> CaptureSelectedOrchardPoolContextUnderLock(
        std::optional<std::span<const MempoolProofView>> proved_entries=std::nullopt);
    // Separate imported transaction-only capture. Reauthenticates actual
    // creating bodies and current membership for EVERY enumerated input;
    // unknown coin queries fail. Does not authorize a block or prehistory.
    std::unique_ptr<SelectedOrchardPoolContext> CaptureImportedOrchardTransactionUnderLock(
        const std::unique_lock<std::mutex>&,std::span<const MempoolProofView>);
    // Compose untrusted exact-current input DATA for this actual body, then
    // use the UNCHANGED compact catalog/stump/body/output-absence capture.
    // Does not sign, commit Ready, admit, or return general coin authority.
    std::unique_ptr<SelectedOrchardPoolContext> CaptureCompactWalletTransactionUnderLock(
        const std::unique_lock<std::mutex>&,const MempoolTransaction&,std::vector<uint8_t>&);
    MempoolSelectionValidation ValidateOrchardSelectionUnderLock(
        std::span<const MempoolTransaction>, uint32_t);
    MempoolOrchardValidation ValidateOrchardPoolUnderLock(
        const MempoolTransaction&, const std::vector<MempoolTransaction>&);
    MempoolOrchardValidation ValidateOrchardPoolProofsUnderLock(
        const MempoolProofView&, std::span<const MempoolProofView>,
        const std::unique_lock<std::mutex>* snapshot=nullptr,
        std::unique_ptr<const ImportedWalletSource>* publication_source=nullptr);
    MempoolSelectionValidation ValidateOrchardSelectionProofsUnderLock(
        std::span<const MempoolProofView>, uint32_t);
    MempoolOrchardReview ReviewOrchardPoolProofsUnderLock(std::span<const MempoolProofView>);
    // Fills in which refused payments of an undone plan are lost. Looks for the
    // other payment in the blocks from `first` to `last`.
    void FindLostPayments(RuntimeReorgReadmission&, uint32_t first, uint32_t last, uint32_t settled_after_blocks) const;
    // Pool policy only, under activation_mutex_: private bodies whose proofs
    // passed. Holds at most the waiting bodies and the newest one.
    struct CheckedOrchardPoolBodies;
    std::shared_ptr<CheckedOrchardPoolBodies> checked_orchard_pool_bodies_;
    uint64_t orchard_pool_proof_checks_=0;
    uint256 orchard_pool_reviewed_tip_;
    // Storage-layout startup regression exercises the actual loader without
    // booting network/wallet services. No public runtime mutation API is added.
    friend struct ShieldedStateStartupTestAccess;
    friend struct RuntimeLegacyConsumerAbsenceTestAccess;
    friend struct RuntimeDeliveryStartupTestAccess;
    // Exercises production activation/candidate retry bookkeeping without a
    // running P2P stack. No alternate activation implementation is used.
    friend struct ActivationRetryTestAccess;
    // Component payment tests install a real isolated index without starting P2P.
    friend struct WalletBatchPaymentTestAccess;
    friend struct PreBaseLookupTestAccess;
    friend struct UtreexoProofCaptureTestAccess;
    friend struct WalletV3MaintenanceTestAccess;
    struct ShieldedStateSnapshot {
        uint256 root;
        uint64_t tree_size{0};
        uint64_t nullifier_count{0};
    };

    bool VerifyForkPointForestUnderLock(CBlockIndex*);
    // Before a stateful reorganisation disconnects anything: does the forest
    // still match the commitment in the active tip's header (the state after
    // that block)? Unavailable: the header's commitment could not be read.
    // The tip is read with whichever reader fits it: the historical decoder
    // cannot read a block that holds an Orchard transaction.
    enum class TipForestCheck { Matches, Mismatch, Unavailable };
    TipForestCheck CheckTipForestBeforeReorgUnderLock(uint256* expected = nullptr, uint256* actual = nullptr);
    bool PrepareRuntimeReorgUnderLock(const std::vector<CBlockIndex*>& disconnect,
        const std::vector<CBlockIndex*>& connect, std::unique_ptr<RuntimeReorgTransition>&);
    bool DisconnectOrchardTip(CBlockIndex*);
    bool ConnectOrchardTip(CBlockIndex*, std::string*, bool*);
    std::optional<storage::LegacyRetirementRecord> DeriveOrchardBoundaryFromSelectedHistoryUnderLock();

    bool LoadShieldedState();
    consensus::SnapshotExportResult ExportOrchardSnapshot(const std::filesystem::path&, bool compact_export = false);
    consensus::SnapshotImportResult LoadOrchardSnapshot(const std::filesystem::path&);
    bool HasPersistedActiveSnapshotBase(const uint256& base_hash, uint32_t base_height) const;
    bool InitOrchardSnapshotStorage();
    bool StartOrchardSnapshotStorage();
    bool InitCompactSnapshotBootstrap(const std::filesystem::path&);
    bool StartCompactSnapshotBootstrap();
    bool AuditOrchardSnapshotBaseUnderLock() const;
    bool LoadSeparatedShieldedState();
    bool PersistShieldedState() const;
    bool PersistImportedShieldedState(const uint256& base_hash, uint32_t base_height) const;
    ShieldedStateSnapshot CurrentShieldedStateSnapshot() const;
    bool PersistShieldedTipMarker(const uint256& tip_hash, uint32_t tip_height) const;

    // #356: Advance the in-memory shielded pool for one stored block during a
    // stateless replay/recovery connect, IFF the shielded pool sits exactly at
    // height-1 (the marker-guard decision — see StatelessReplayShieldedDecision).
    // Shared funnel for the ABC-CSN reorg replay loop and the ConnectTip
    // crash-recovery branch so neither hand-rolls the delta+capture+apply
    // sequence.
    //
    //   marker.height == height-1 -> apply, applied_out=true, undo_out filled
    //   marker.height >= height    -> skip (already applied), applied_out=false,
    //                                 returns true with no mutation
    //   marker.height <  height-1  -> returns false (loud: contiguous-recovery
    //                                 invariant broken)
    //
    // On the apply path, pre_block_shielded_frontier is captured BEFORE the
    // apply (mirroring ConnectBlockInternal); pre_reset_shielded_epoch is filled
    // by ApplyBlockShieldedSection when height == the epoch-reset height.
    // `fallback_spent_outputs` is forwarded to ComputeShieldedDeltasForStoredBlock
    // as the already-validated replay metadata, taking precedence over an
    // older embedded payload that may have no spent-output metadata.
    bool ApplyStatelessReplayShielded(const Block& block, uint32_t height,
                                      consensus::BlockUndo& undo_out, bool& applied_out,
                                      std::string& error,
                                      const std::vector<consensus::SpentOutputData>*
                                          fallback_spent_outputs = nullptr);
    // Phase 3b step 6: RestoreShieldedFrontierFromUndoBlock,
    // ReplayShieldedBlockForward, and RecoverShieldedStateFromTipMarker
    // were deleted. Their only purpose was to reconcile partial-state
    // mismatches between ShieldedTipMarker and the shielded frontier
    // flat file; option 1 (frontier blob + anchor history blob +
    // marker into the unified WriteBatch) makes those mismatches
    // structurally unreachable through ConnectTip/DisconnectTip.
    // Mismatches encountered now are real corruption and fail loud.
    bool VerifyOrBootstrapShieldedTipMarker(const uint256& tip_hash, uint32_t tip_height);
    bool RewindShieldedStateToActiveTipForStartup(uint32_t stored_tip_height);
    // #585: shielded arm of the self-heal realign — rewind the shielded state +
    // tip marker down to active_tip_ after the self-heal lowers it, so the shielded
    // invariant does not trip SAFE MODE. No-op when the marker is not ahead.
    void RealignShieldedStateToActiveTipAfterHeal();
    bool RangeHasShieldedActivity(uint32_t start_height, uint32_t end_height) const;

    // Centralized AssumeUTXO state transitions keep in-memory flags and
    // persisted metadata in sync across load/restore/rollback paths.
    // `persist_metadata=true` only for fresh snapshot loads.
    // `persist_metadata=false` restores in-memory state from persisted metadata
    // without rewriting the stored base block/height markers.
    void SetAssumeUTXOState(const uint256& base_block, uint32_t base_height, bool persist_metadata);
    // `clear_persisted_metadata=true` fully exits AssumeUTXO mode by clearing
    // both in-memory state and persisted metadata.
    // `clear_persisted_metadata=false` clears only the in-memory flags.
    /**
     * Push the deferred-drain ceiling to the scheduler from CURRENT state.
     *
     * One function for arm AND disarm, called from every place the mode can
     * change, because the two drifting apart is exactly how this broke: the
     * ceiling was armed only at the tail of a missing-bodies pass, and the
     * completing pass returned before reaching it, so it was never cleared.
     * A stuck ceiling stops every drain above the base for the life of the
     * process -- after promotion, when the tip legitimately must pass it.
     *
     * Safe to call when no scheduler is wired; it is then a no-op.
     */
    void PublishDeferredDrainCeiling();

    void ClearAssumeUTXOState(bool clear_persisted_metadata);
    bool VerifyStrictArchivalStartup(uint32_t tip_height) const;

    // D.2 (Apr 30 2026): walk back from `tip_height` for up to
    // `max_blocks` blocks (0 = all the way to genesis) and verify that
    // every block whose persisted metadata has BLOCK_HAVE_UNDO=true also
    // has a readable undo entry in the flatfile at (undo_file, undo_pos,
    // undo_size). Returns false on the FIRST mismatch and writes a
    // chainstate_recovery.marker pointing to the offending height/hash —
    // operators see "active tip undo unreadable at height N" at startup
    // instead of wedging at the first DisconnectTip.
    //
    // Cheap-mode caller passes max_blocks = e.g. 256 (audit only the
    // tail of the active chain, the part most likely to be reorged).
    // Full-mode caller passes 0 to scan from genesis.
    // Non-const because it may invoke ScheduleChainstateRecovery (writes
    // a chainstate_recovery.marker file) on detected coverage gaps.
    bool VerifyActiveChainUndoCoverage(uint32_t tip_height,
                                       uint32_t max_blocks_back);

    // ATOMIC ACTIVE-TIP PUBLICATION INVARIANT (Apr 30 2026, 2638fa872+).
    //
    //   A block must not become the active tip until all data needed
    //   to disconnect it is durably committed.
    //
    // Pre-fix the unified batch already covered most of this — undo
    // flatfile fsync precedes the rocksdb batch, the batch itself
    // commits {UTXO, txindex, utreexo checkpoint, UD:<hash> sidecar
    // [P1], header metadata with BLOCK_HAVE_UNDO + undo_file/pos/size
    // [D.1], shielded markers, setTip, height index} atomically. But
    // there was no programmatic check pinning the rule: a future
    // refactor could re-introduce a path that publishes a tip without
    // one of those materials, and only a sibling-race wedge would
    // surface the regression.
    //
    // This helper performs a DURABLE READ of the persisted disconnect
    // material for `hash`:
    //
    //   - getHeaderMetadata(hash).status_flags has BLOCK_HAVE_UNDO
    //   - metadata.undo_size > 0
    //   - block_storage_->readUndo({file,pos,size}) succeeds
    //   - if Utreexo is active at `height`: chain_db has UD:<hash> blob
    //
    // It is invoked:
    //
    //   1. Inside ConnectTip immediately before `active_tip_ = X` for
    //      the canonical advancement path. Hard-abort under regtest;
    //      log + safe-mode under mainnet/testnet to refuse further
    //      chain advancement until operator review.
    //
    //   2. By VerifyActiveChainUndoCoverage at startup, per active
    //      chain block in the audit window.
    //
    // Out-of-scope (intentional): non-canonical `active_tip_ = X`
    // sites that move the tip BACKWARD (DisconnectTip rollbacks,
    // snapshot restores, startup loads). Those don't violate the
    // invariant — the tip they set has long been published and its
    // disconnect material was committed at original-publish time.
    struct DisconnectMaterialCheck {
        bool durable;
        std::string failure_reason;  // empty when durable
    };
    // Strict variant. Performs ALL of:
    //   - chaindb header metadata reads (BLOCK_HAVE_UNDO, undo_size > 0)
    //   - flatfile undo bytes read AND UndoRecord::Deserialize parse
    //   - sanity checks on decoded undo (created non-empty, spent count
    //     == sum of non-coinbase tx inputs, pre_block_shielded_frontier
    //     present iff block has shielded txs)
    //   - chaindb UD:<hash> sidecar read (utreexo-active heights)
    //   - UTXO read-back: coinbase output 0 in chaindb post-publish,
    //     but ONLY while that coinbase is still immature. Past
    //     COINBASE_MATURITY confirmations a coinbase output 0 may be
    //     legitimately spent (gettxout == null), which is normal chain
    //     state — not an atomicity failure. `reference_tip_height` is
    //     the chain tip the caller is reasoning from; the read-back is
    //     skipped when (reference_tip_height - height) >= maturity.
    //     The post-commit ConnectTip caller passes the freshly-connected
    //     tip (depth 0, always immature) so its atomicity invariant is
    //     still fully exercised; only the deep startup-audit walk-back
    //     skips, where a spent coinbase used to raise a false
    //     chainstate_recovery.marker.
    //
    // The block must be supplied because the structural sanity checks
    // and shielded-presence check need to inspect tx_count, vin, and
    // shielded txs. Caller can ReadStoredBlock once and pass it.
    // The coinbase output-0 read-back inside this function is maturity-
    // gated via dinero::daemon::CoinbaseReadbackApplies (see
    // include/daemon/coinbase_readback_gate.h) so a legitimately-spent
    // mature coinbase does not raise a false chainstate_recovery.marker.
    DisconnectMaterialCheck CheckBlockDisconnectMaterialDurable(
        const Block& block, const uint256& hash, uint32_t height,
        uint32_t reference_tip_height) const;

    // Reasons a code path may publish (or republish) the in-memory
    // active_tip_ pointer. Each direct-assignment site documents its
    // intent at the call. Only `kAdvancement` is required to satisfy
    // the publication invariant — the others move the tip backward,
    // restore from durable state, or run before the chaindb is fully
    // initialized.
    enum class TipPublishReason : uint8_t {
        kAdvancement,         // ConnectTip's canonical success path
        kRollback,            // DisconnectTip moves tip backward to parent
        kStartupLoad,         // Loading persisted chaindb tip into memory at boot
        kSnapshotRestore,     // AssumeUTXO snapshot restoration
        kEarlyInitGenesis,    // Genesis block during pre-validator init
        kCSNDisconnect,       // Stateless-client lightweight disconnect
        kReorgInvalidate,     // invalidateblock RPC or candidate-graph rejection
        kSelfHealRealign,     // ActivateBestChain self-heal: realign in-memory to durable
    };
    static const char* TipPublishReasonName(TipPublishReason r);

    // The single setter for the in-memory active_tip_ pointer. Logs
    // intent + height + hash. For `kAdvancement` the caller is expected
    // to have already verified the publication invariant via
    // CheckBlockDisconnectMaterialDurable (ConnectTip does this
    // immediately before invoking PublishActiveTip).
    //
    // Pre-fix the in-memory active_tip_ was set by 13 direct
    // assignments scattered across this file. Consolidating them into
    // one setter makes the code structurally enforce "ConnectTip is
    // the only writer of active chain advancement" — every other site
    // documents its non-advancement reason at the call.
    /**
     * Publish the active tip. CALLER MUST HOLD activation_mutex_.
     *
     * This is the real setter. It ASSERTS the lock rather than taking it:
     * ExtendsActiveTipLocked reads active_tip_ under this mutex, so every
     * writer must hold it too, and an assertion at the single write point
     * makes a lockless writer fail loudly instead of racing.
     *
     * Asserting rather than acquiring is deliberate. A leaf function that
     * grabs a lock hides the ordering from its callers and re-acquires on
     * every publish -- including the per-block connect path, where the caller
     * already holds it. Lock acquisition belongs at the OUTER operation
     * boundary, where the order is visible and taken once.
     */
    // After asserting the caller's activation lock, publication uses fixed-size
    // copies under the observer mutex. Synchronization failure is fatal; logging
    // is best-effort after publication and cannot throw back to a committed caller.
    void PublishActiveTipLocked(CBlockIndex* tip, TipPublishReason reason);

    /**
     * Convenience wrapper for callers that genuinely do not hold the lock --
     * startup, snapshot import, and the operator tip-rebind path.
     *
     * Acquires activation_mutex_ and delegates. Use PublishActiveTipLocked
     * directly from any path that already holds it; going through here would
     * re-enter the recursive mutex for nothing.
     */
    void PublishActiveTip(CBlockIndex* tip, TipPublishReason reason);

    // D.3 (Apr 30 2026): regenerate an UndoRecord from the block body
    // alone, used by DisconnectTip when ReadStoredUndo fails.
    //
    // Currently handles the trivial case (no non-coinbase inputs +
    // no shielded txs): `spent` is empty, `created` = every coinbase
    // output, no shielded frontier required. This unsticks the
    // sibling-race wedge the fleet hit at height 10347 — every
    // coinbase-only sibling is recoverable without any prevout I/O.
    //
    // Returns Ok with the regenerated record on success. Returns
    // Internal/NotFound if the block has non-coinbase inputs or
    // shielded txs (those need full prevout / shielded reverse-apply
    // and are intentionally out of scope for this minimal fallback).
    StatusOr<UndoRecord> RegenerateUndoFromBlockTrivial(const Block& block) const;

    // D.3-full (Apr 30 2026): full prevout-lookup undo regeneration.
    // For each non-coinbase input the block consumes, finds the
    // creating tx via the txindex, reads the parent block from
    // flatfile storage, extracts the spent output's value /
    // scriptPubKey / coinbase flag / height / confidential commitment,
    // and reconstructs the SpentCoin. Combined with the block's own
    // outputs (created), this produces a complete UndoRecord
    // equivalent to the one ConnectTip would have written.
    //
    // Cost: one txindex lookup + one flatfile block read per spent
    // input. For typical blocks (10s of inputs) this is sub-second.
    //
    // Limitations:
    //   - Returns Internal if the block contains shielded txs. Shielded
    //     reverse-apply requires reconstructing pre_block_shielded_frontier
    //     from the live shielded tree and is a separate task.
    //   - Returns NotFound if a prevout's tx is missing from the
    //     txindex (e.g., index pruned). DisconnectTip then falls
    //     through to the recovery-marker path.
    StatusOr<UndoRecord> RegenerateUndoFromBlock(const Block& block) const;

    bool HasFlatfileBlockBody(const uint256& hash) const;
    bool HasStoredBlockBody(const uint256& hash) const;
    StatusOr<Block> ReadStoredBlock(const uint256& hash) const;
    StatusOr<UndoRecord> ReadStoredUndo(const uint256& hash) const;
    void ScheduleChainstateRecovery(const std::string& reason, const std::string& source_tag);

    // ❌ DELETED: std::unique_ptr<ChainManager> chain_manager_ (uses global g_chain_manager instead)
    // ❌ DELETED: std::unique_ptr<ChainDB> chain_db_ (violated ONE DB Definition)
    // ChainDB is owned by global g_chain_manager, constructed by DaemonApp
    mutable std::mutex wallet_index_use_mutex_;
    // One retained phone activation-prefix replay. Later captures extend its
    // tail with new outbox events instead of re-verifying the whole history.
    // Serializes replay capture; never held by a caller of activation_mutex_.
    mutable std::mutex phone_replay_mutex_;
    mutable std::shared_ptr<const RuntimeAccountReplay> phone_replay_;
    mutable std::optional<std::pair<uint32_t,uint256>> phone_replay_base_;
    mutable std::atomic<uint64_t> phone_replay_full_builds_{0},phone_replay_extensions_{0},phone_replay_source_reads_{0};
    mutable std::mutex phone_replay_progress_mutex_;
    mutable PhoneReplayProgress phone_replay_progress_;
    // Full activation-origin sources previously rebuilt and reverified the
    // entire retained outbox for each wallet delivery and Orchard RPC. The
    // immutable view may be shared while current; tail extension requires its
    // sole owner and otherwise falls back to a fresh verified capture.
    mutable std::mutex full_replay_mutex_;
    mutable std::shared_ptr<const RuntimeAccountReplay> full_replay_;
    // How long a caller waits for another reader to let go of the retained
    // full view before a full capture is paid for.
    static constexpr std::chrono::milliseconds kFullReplayHeldWait{250};
    // Delivery passes that may answer "not this pass" in a row while the
    // retained view stays held, before one of them pays for a full capture.
    static constexpr uint32_t kFullReplayWorkerRefusals=30;
    mutable std::atomic<uint32_t> full_replay_worker_refusals_{0};
    // Wallet reads that may be told "ask again" in a row for the same reason.
    // A page asks every few seconds, so this is about a minute.
    static constexpr uint32_t kFullReplayReaderRefusals=20;
    mutable std::atomic<uint32_t> full_replay_reader_refusals_{0};
    // Consecutive "kept, retry" answers for a held phone replay (retained_replay_policy.h).
    mutable std::atomic<uint32_t> phone_replay_held_refusals_{0};
    // Observational counters, for the log only: reads that waited for a
    // reader of a retained replay, and held phone replays kept for a retry.
    mutable std::atomic<uint64_t> phone_replay_reader_waits_{0},phone_replay_kept_{0},full_replay_reader_waits_{0};
    // Test only, empty in the daemon: runs in the v3 Pending branch between
    // the transparent reconcile and the Orchard delivery read, so a test can
    // land a block there.
    std::function<void()> test_after_v3_pending_reconcile_;
    std::optional<uint32_t> test_best_header_height_;
    mutable std::atomic<uint64_t> full_replay_full_builds_{0},full_replay_extensions_{0};
    // Outbox head whose material needs the phone activation prefix while no
    // verified history is available. Until the head changes or history is
    // ready, a capture refuses without re-reading the whole outbox.
    mutable std::mutex phone_prefix_pending_mutex_;
    mutable std::optional<std::pair<uint64_t,uint256>> phone_prefix_pending_head_; // sequence, digest
    mutable std::condition_variable wallet_index_use_changed_;
    std::map<std::thread::id,size_t> wallet_index_uses_by_thread_;
    size_t wallet_index_uses_=0;
    // Shares the shutdown admission mutex, but counts a distinct resource use.
    // A newly constructed service permits isolated setup reads; Init closes
    // admission while replacing state and reopens only after successful setup.
    std::map<std::thread::id,size_t> selected_read_uses_by_thread_;
    size_t selected_read_uses_=0;
    // Startup audit uses are deliberately separate: they never authorize a
    // nested ordinary selected read while initialization remains unpublished.
    std::map<std::thread::id,size_t> compact_startup_uses_by_thread_;
    size_t compact_startup_uses_=0;
    bool selected_read_accepting_=true;
    std::atomic<bool> orchard_phone_history_requested_{false};
    bool wallet_index_accepting_=false;
    bool wallet_index_stopping_=false;
    std::thread::id wallet_index_stopping_thread_;
    std::unique_ptr<UTXOIndex> utxo_index_;                    // UTXO set index (wallet-owned UTXOs only)
    std::unique_ptr<consensus::ConsensusUTXOSet> consensus_utxo_set_; // Phase 2: Pure in-memory UTXO set (owns forest)
    std::unique_ptr<indexing::UTXOPositionIndex> utxo_position_index_; // Phase 11a: UTXO → Utreexo position mapping (indexing layer)
    std::unique_ptr<consensus::BlockValidator> block_validator_; // Production consensus validator (reorg fix)
    std::optional<consensus::ValidationMode> pending_validation_mode_; // Deferred until block_validator_ created
    consensus::shielded::CommitmentTree shielded_tree_;
    consensus::shielded::NullifierSet shielded_nullifiers_;
    consensus::shielded::AnchorHistory shielded_anchor_history_;  // Phase 3 wave 1
    std::filesystem::path shielded_frontier_path_;
    // Dependencies from context
    std::shared_ptr<class LoggerService> logger_;
    std::shared_ptr<class ConfigService> config_;

    // Phase 39: Direct ChainDB access (non-owning pointer, set by DaemonApp)
    ChainDB* chain_db_ = nullptr;
    std::shared_ptr<ChainDB> chain_db_owner_;
    std::shared_ptr<BlockStorage> block_storage_;

    // Phase 41: BlockIndex graph for fork tracking and reorg logic
    std::unordered_map<uint256, std::unique_ptr<class CBlockIndex>> block_index_;
    BlockCandidates candidates_;
    // Set only while ActivateBestChain imports a header branch, under
    // activation_mutex_: the entry just shown to have block bodies all the way
    // down to a connected base. Its child then needs no walk of its own (see
    // HasBranchDataToConnectedBase). Null at every other time.
    const class CBlockIndex* import_pass_branch_data_proven_ = nullptr;
    // How many times HasBranchDataToConnectedBase walked a whole branch.
    uint64_t branch_data_full_walks_ = 0;
    // How far the best header chain above the tip has been queued already. While
    // that chain and the tip only grow, the next import starts there. Forgotten
    // when a block leaves the queue for another reason than its child's arrival.
    struct ForwardImport {
        uint256 best_header;
        uint32_t tip_height = 0;
        uint32_t next = 0;  // The first block that is not queued yet.
    };
    std::optional<ForwardImport> forward_import_;
    uint64_t branch_entries_imported_ = 0;  // Looked at by all imports so far.
    consensus::ActivationRetryTracker activation_retries_;
    OrchardRefusedBlocks refused_orchard_blocks_;
    // Stops offering an invalid block and everything built on it, and offers
    // its parent again. Writes nothing to disk. False when the block is on the
    // active chain, which is never refused this way. Under activation_mutex_.
    bool RefuseOrchardBlockUnderLock(const uint256& hash, uint32_t height);
    // Throws away this node's stored copy if it is exactly this one, so that
    // another copy can be fetched. True when it did. Under activation_mutex_.
    bool DiscardDamagedOrchardCopyUnderLock(const uint256& hash, uint32_t height,
                                            const std::vector<uint8_t>& copy);
    // Undoes what AddCandidate did for this entry. Under activation_mutex_.
    void WithdrawCandidateUnderLock(class CBlockIndex* index);
    // Damaged copies thrown away whose block should be requested again.
    std::set<uint256> pending_orchard_refetches_;
    uint64_t discarded_orchard_copies_{0};  // Under activation_mutex_.
    // The candidate whose preparation failed last without blaming a block.
    std::optional<uint256> last_undecided_activation_;
    std::unordered_map<uint256, std::vector<class CBlockIndex*>> orphan_pool_;
    class CBlockIndex* active_tip_ = nullptr;  // Current active chain tip

    // #439: value-copy of the active tip identity, published by PublishActiveTip
    // (the single setter for active_tip_) under its own mutex. GetSyncSnapshot()
    // reads these instead of dereferencing active_tip_, which would otherwise
    // race with chain advancement. Kept separate from any broader chainstate
    // lock so a sync-status read never contends with block connection.
    mutable std::mutex published_tip_mutex_;
    bool     published_tip_valid_ = false;
    uint256  published_tip_hash_;
    uint32_t published_tip_height_ = 0;
    std::string published_tip_chainwork_;
    // AnnotatedRecursiveMutex, not std::recursive_mutex: the paths that compare
    // and then write block failure flags MUST hold this, and AssertHeld turns
    // that from a comment into an enforced invariant. Satisfies Lockable, so
    // every existing lock_guard/unique_lock site is unchanged.
    mutable AnnotatedRecursiveMutex activation_mutex_;  // Protects selected transitions and activation binding
    // Light v2 read cache (per-block Orchard states); only under activation_mutex_.
    mutable OrchardLightHistory orchard_light_history_;
    // One root owns detached activation through capture, proof completion and
    // selected binding. Competing roots defer; recursive selected-lock calls
    // retain their existing consume-only path without acquiring this mutex.
    std::mutex activation_prepare_mutex_;
    // Keep exclusive ownership, but install destruction only in the real
    // runtime factory. Backend-OFF services retain an empty owner and do not
    // reference a destructor whose implementation is absent from that build.
    using CompletedActivationOwner = std::unique_ptr<CompletedOrchardActivationStartup,
        void (*)(CompletedOrchardActivationStartup*)>;
    CompletedActivationOwner completed_activation_{nullptr, nullptr};
    const daemon::DatadirGuard* completed_activation_guard_=nullptr;
    // Declared after the bound mutex and database owner so it is destroyed
    // first. Database handoff refuses replacement while this owner exists.
    std::unique_ptr<CompactStartupState> compact_startup_;
    std::unique_ptr<OrchardSnapshotStartupState> orchard_snapshot_startup_;
    std::atomic<bool> orchard_compact_bootstrap_pending_{false};
    bool snapshot_bootstrap_requires_burial_=false;

    // Phase 43: Safe mode state (deep reorg protection)
    void AnnounceSafeMode(const std::string& reason);
    bool safe_mode_active_ = false;   // a fault: also stops chain transitions
    bool deep_reorg_pause_ = false;   // a deep reorg: pauses mining and payments

    // Phase 3b step 3 part 2: journal-row startup verification runs
    // once per process at first canonical activation. Subsequent
    // ActivateBestChain calls (P2P-driven, mining-loop-driven, etc.)
    // skip the check — by then the daemon has been mutating live
    // state, so the journal-row vs DSRH-v2 comparison no longer
    // catches a startup-side partial-commit; it would just race.
    bool journal_verified_at_startup_ = false;
    std::string safe_mode_reason_;
    ReorgLog reorg_log_;
    std::chrono::steady_clock::time_point safe_mode_entered_time_;

    // Crash safety: Incomplete reorg detection
    bool incomplete_reorg_detected_ = false;

    // Header chain stalling detection (Bitcoin Core: demote unavailable chains)
    uint256 stalled_header_tip_{};                                    // Hash of header chain tip we're waiting on
    std::chrono::steady_clock::time_point stalled_header_first_seen_; // When we first noticed blocks missing
    bool stalled_header_tracking_ = false;
    static constexpr int HEADER_STALL_TIMEOUT_SECONDS = 600;         // 10 minutes
    mutable std::mutex header_announcement_mutex_;
    std::unordered_map<std::string, std::vector<std::string>> header_announcing_peers_;
    std::unordered_set<std::string> stalled_missing_block_hashes_;

    // Blocks whose data exists in ChainDB (hasBlock OK) but cannot be parsed.
    // Self-synchronizing: accessed from the scheduler-drain/peer thread
    // (clear) AND from activation_mutex_ holders (mark/contains) — see
    // UnreadableBlockSet for the corruption history that motivated the type.
    UnreadableBlockSet unreadable_blocks_;

    // Forest checkpoint delta campaign phase 0 instrumentation.
    // pending_forest_checkpoint_bytes_ carries the size of the forest blob
    // serialized while connecting the current block (main ConnectTip batch
    // or CommitConnectedBlockBookkeeping) to the RecordBlockConnectStats
    // call at ConnectTip's success returns. ConnectTip is serialized, so a
    // plain member suffices.
    SyncStatsRecorder sync_stats_;
    uint64_t pending_forest_checkpoint_bytes_ = 0;
    void RecordBlockConnectStats(uint32_t height,
                                 std::chrono::steady_clock::time_point connect_start);

    // Forest checkpoint delta campaign phase 2
    // (docs/design/forest-checkpoint-deltas.md): startup restore replays the
    // per-block UD:<blockhash> delta sidecars forward over the checkpoint
    // forest, (checkpoint_height, target_height], verifying the root against
    // every block header on the way. Pure in-memory; no ChainDB writes.
    // Replays into a working copy and swaps it in only on full success, so
    // a failed replay leaves the checkpoint-state forest untouched for the
    // existing body-based catch-up/recovery machinery.
    bool ReplayForestDeltasToTip(uint32_t checkpoint_height,
                                 uint32_t target_height, std::string* error);

    mutable std::atomic<uint64_t> legacy_body_fallback_reads_{0};
    mutable std::atomic<uint64_t> legacy_undo_fallback_reads_{0};
    bool strict_archival_reads_{false};

    // Phase 42: AssumeUTXO state (snapshot-based fast sync)
    std::atomic<bool> assumeutxo_active_{false};  // True if loaded from snapshot
    mutable std::mutex assumeutxo_base_block_mutex_;
    uint256 assumeutxo_base_block_;            // Block hash where UTXO set was snapshotted
    std::atomic<uint32_t> assumeutxo_base_height_{0};  // Height where UTXO set was snapshotted
    // Snapshot base height once history was PROMOTED into ChainDB (or restored
    // as fully_validated). NEVER cleared by ClearAssumeUTXOState: the
    // fork-below-base fatal rule (spec: Fatal Mismatch Semantics) is not
    // mode-scoped — undo below the audited tail does not exist even after the
    // assumeutxo markers are gone, so ActivateBestChain must keep refusing
    // (fatally) any reorg whose fork point dips below this height. 0 = unset.
    uint32_t promoted_base_height_ = 0;

    // Forward-connect (mobile profile) support: one-time INFO when the #361
    // tip hold is bypassed, and the durable promotion-completion marker that
    // replaces setTip(base) as the advanced-tip commit point. The marker is
    // keyed by the base block hash, so a future different-base lifecycle can
    // never be satisfied by a stale one.
    bool assumeutxo_forward_connect_logged_ = false;
    // Classic AssumeUTXO deliberately holds the active tip at the snapshot
    // base until history promotion.  Remember the one-time diagnostic emitted
    // when ActivateBestChain defers the post-base header branch; without this
    // guard every arriving (often duplicate) body can produce another log line.
    bool assumeutxo_header_import_deferred_logged_ = false;

    // FIX 2 (issue #186) + rc24.1 single-flight guard: deferred snapshot-bootstrap
    // state machine (peeked at startup; block download is deferred while Pending
    // OR Loading). Only ONE thread may win the Pending -> Loading transition and
    // call LoadSnapshot; all other callers return. Set Pending only on a fresh
    // datadir. Atomic: read by the scheduler's defer predicate (network thread),
    // transitioned from the header-processing + periodic daemon threads.
    //   Inactive --(startup: fresh + snapshot configured)--> Pending
    //   Pending  --(base hash on header chain; CAS winner)---> Loading --> Loaded
    //   Pending  --(load failed | headers passed base height)-> Fallback
    std::atomic<SnapshotBootstrapState> snapshot_bootstrap_state_{SnapshotBootstrapState::Inactive};
    std::string snapshot_bootstrap_path_;
    uint256 snapshot_bootstrap_base_hash_;
    uint32_t snapshot_bootstrap_base_height_ = 0;
    // Serializes LoadSnapshot across the auto-bootstrap path AND the manual RPC
    // path so the consensus UTXO set is never mutated concurrently (rc24.1 crash).
    std::mutex snapshot_load_mutex_;
    // Protected by activation_mutex_. This is ONLY an owned publication
    // interval, never state validity or permission to reset SafeMode.
    bool snapshot_import_publishing_=false;
    class SnapshotImportPublication final {
    public:
        SnapshotImportPublication(ChainstateService&,std::unique_lock<std::mutex>&);
        ~SnapshotImportPublication();
        SnapshotImportPublication(const SnapshotImportPublication&)=delete;
        SnapshotImportPublication& operator=(const SnapshotImportPublication&)=delete;
    private:
        ChainstateService& source_;
        std::unique_lock<std::mutex>& owner_;
        const std::thread::id thread_=std::this_thread::get_id();
    };
    friend struct SnapshotImportPublicationTestAccess;

    // Phase 44: Background validation state (parallel validation of assumed UTXO)
    BackgroundValidationStatus bg_validation_status_ = BackgroundValidationStatus::NotStarted;
    uint32_t bg_validation_current_height_ = 0;    // Current height being validated
    uint32_t bg_validation_blocks_validated_ = 0; // Total blocks validated
    std::string bg_validation_error_;              // Error message if failed
    std::unique_ptr<std::thread> bg_validation_thread_;  // Background validation worker
    std::atomic<bool> bg_validation_should_stop_{false}; // Signal to stop worker
    std::atomic<bool> snapshot_import_stop_requested_{false}; // Shutdown only: ends an import and wallet replays
    mutable std::mutex bg_validation_mutex_;       // Protects background validation state

    // #298 wake-on-store: a newly stored backfill body fires the scheduler's
    // SetOnBackfillBodyStored callback, which flips bg_validation_body_arrived_
    // and notifies bg_validation_cv_ so the worker re-reads immediately instead
    // of polling a fixed 30s. The stop paths set bg_validation_should_stop_
    // under bg_validation_wait_mutex_ then notify, so shutdown never waits the
    // full backstop (no lost-wakeup race). bg_requested_heights_ is touched
    // only by the worker thread (the callback only flips the atomic+cv), so it
    // needs no lock: it records heights reported missing/re-requested so a
    // height that later becomes readable logs "body arrived" exactly once.
    std::condition_variable bg_validation_cv_;
    std::mutex bg_validation_wait_mutex_;
    std::atomic<bool> bg_validation_body_arrived_{false};
    std::map<uint32_t, bool> bg_requested_heights_;
    // #298: armed only while validation is waiting for re-requested gap bodies
    // (backfill stalled). The scheduler's per-store wake callback no-ops unless
    // this is set, so bulk backfill's ~40k stores don't each trigger a re-scan.
    std::atomic<bool> bg_validation_awaiting_bodies_{false};

    // #298 hang-watchdog state. Touched ONLY by CheckHangWatchdog(), which is
    // called from the single p2p scheduler tick thread — so it needs no lock.
    // Tracks the last bg/foreground heights seen making progress and when.
    bool watchdog_initialized_ = false;
    uint32_t watchdog_last_bg_height_ = 0;
    uint32_t watchdog_last_fg_height_ = 0;
    std::chrono::steady_clock::time_point watchdog_last_progress_time_{};

    // AssumeUTXO fatal state machine; lazily constructed once utxo_index_
    // exists (EnsureAssumeUtxoLifecycle()).
    std::unique_ptr<assumeutxo::AssumeUtxoLifecycle> assumeutxo_lifecycle_;
    std::mutex assumeutxo_lifecycle_init_mutex_;
    void EnsureAssumeUtxoLifecycle();

    // Phase 45: IBD state (snapshot-accelerated initial block download)
    std::atomic<IBDStatus> ibd_status_{IBDStatus::NotInIBD};  // Current IBD status
    std::atomic<uint32_t> ibd_network_height_{0};             // Highest height that a peer reported
    // The wallet session in which a v3 wallet was last certified again because
    // its file and its index did not fit: once is enough for each.
    std::atomic<uint64_t> v3_renewed_session_{0};
    std::atomic<std::chrono::steady_clock::time_point> headers_complete_since_{
        std::chrono::steady_clock::time_point::max()};        // See NoteHeadersComplete
    std::chrono::steady_clock::time_point ibd_last_update_; // Last time we checked IBD status
    std::atomic<bool> services_ready_{false};       // True if services can be used
    // IBD_THRESHOLD_BLOCKS: how many blocks behind the estimated network tip
    // the node must be before IsInIBD() returns true.
    //
    // Original value was 1000, which caused a real incident on 2026-04-18 where
    // nodes (LA, Mac) exited IBD with ~700-block gaps because their cached
    // ibd_network_height_ was a stale peer-handshake value. Once IsInIBD()
    // flipped false, the BlockDownloadScheduler stopped aggressive fetching
    // and those nodes wedged mid-catchup.
    //
    // 24 keeps the node in IBD until it's within ~24 blocks of the network
    // height (GetNetworkHeight), which at 5-min block targets is
    // about 2 hours — short enough that normal operation never re-enters
    // IBD from a brief disconnect, but long enough that a node recovering
    // from an outage will stay in aggressive-fetch mode until it's effectively
    // caught up.
    static constexpr int IBD_THRESHOLD_BLOCKS = 24;

    // Phase 46: Pruning state (snapshot-based disk optimization)
    PruningMode pruning_mode_ = PruningMode::Disabled;   // Current pruning mode
    bool pruning_enabled_ = false;                       // True if pruning is enabled
    uint32_t pruned_height_ = 0;                         // Highest block that's been pruned
    uint64_t target_disk_usage_mb_ = 10000;              // Target disk usage in MB (default: 10GB)
    uint64_t blocks_pruned_count_ = 0;                   // Total blocks pruned
    uint64_t bytes_freed_ = 0;                           // Total bytes freed by pruning
    static constexpr int PRUNING_SAFETY_MARGIN = 1000;   // Keep last N blocks for reorg protection

    void RunPostConnectStorageCleanup() noexcept;
    std::function<bool()> post_connect_storage_cleanup_;
    std::optional<std::string> post_connect_storage_cleanup_warning_;
    std::string datadir_;
    bool started_ = false;
    // Thread-safe mirror of started_ for cross-thread readiness checks
    // (issue #751): the download scheduler's drain thread can begin ticking
    // before this service finishes Start(), and ProcessIncomingStoredBlock's
    // "service not started" guard returns TEMPORARY_FAIL for that entire
    // window — escalating a false "#371 storage wedge" alarm after 50 ticks.
    // started_ itself is plain-bool and read/written under this service's own
    // lock discipline elsewhere; this flag exists solely so IsStarted() can be
    // polled from a different thread without taking that lock or depending on
    // its context.
    std::atomic<bool> started_flag_{false};

    // Phase C.1 v2: P2P service for block broadcasting
    std::shared_ptr<class P2PService> p2p_service_;

    // Phase G.2: Block relay manager for block announcements
    std::shared_ptr<class BlockRelayManager> block_relay_manager_;

    // P2P fix: Header chain selector for header sync
    std::shared_ptr<dinero::consensus::HeaderChainSelector> header_chain_selector_;

    // Phase C.1 v2: Orphan block pool for P2P blocks with missing parents
    std::unique_ptr<p2p::OrphanBlockPool> p2p_orphan_pool_;

    // Phase 3D: Wallet notification registry
    std::vector<WalletNotifier*> wallet_notifiers_;

    // Phase 9.2: Chain oracle for Lightning event forwarding
    std::unique_ptr<class ipc::ChainOracleClient> chain_oracle_client_;

    // Phase 9.2: Time oracle for Lightning block height tracking
    std::unique_ptr<class ipc::TimeOracleClient> time_oracle_client_;

    // Phase 9.2: Transaction oracle for Lightning TX confirmation tracking
    // Phase 9.3: Changed to shared_ptr (shared with WatchRegistrationServer)
    std::shared_ptr<class ipc::TransactionOracleClient> transaction_oracle_client_;

    // Phase P.2: BridgeNode for Utreexo proof pre-caching at connect time
    std::shared_ptr<network::BridgeNode> bridge_node_;
    std::shared_ptr<consensus::ProofGossipManager> proof_gossip_manager_;

    // Ensure a header-validated branch exists in the BlockIndex graph with
    // correct ancestry and cumulative chainwork before using it as active_tip_.
    class CBlockIndex* EnsureHeaderBranchIndexed(const uint256& tip_hash,
                                                 bool mark_chain_valid,
                                                 consensus::OrchardSnapshotStop stop = {});

    // CSN reorg support: StatelessNode for forest checkpoint restore during reorg
    std::shared_ptr<network::StatelessNode> stateless_node_;
    std::atomic<uint32_t> csn_reorg_reset_height_{0};
    // Under activation_mutex_; drained only after leaving that lock.
    std::set<uint256> pending_csn_body_refetches_;
    std::shared_ptr<pool::PoolManager> pool_manager_;

    // Phase C.3: Block download scheduling (Phase 3)
    struct BlockDownloadRequest {
        std::string block_hash;
        std::string peer_addr;
        std::chrono::steady_clock::time_point request_time;
    };

    mutable std::mutex block_request_state_mutex_;
    std::map<std::string, BlockDownloadRequest> in_flight_blocks_;  // hash -> request info
    std::set<std::string> completed_blocks_;  // hashes of blocks we already have
    size_t next_peer_index_ = 0;  // Round-robin peer selection counter
    static constexpr int BLOCK_REQUEST_TIMEOUT_SECONDS = 30;
    // Nodes that lack a block we asked them for, and since when we know.
    std::map<std::pair<uint256, std::string>, std::chrono::steady_clock::time_point> blocks_not_found_;

    // Missing-parent diagnostic rate limiting (per-peer + global)
    struct MissingParentDiagRateLimitState {
        std::chrono::steady_clock::time_point window_start;
        uint32_t emitted_in_window = 0;
        uint32_t suppressed_in_window = 0;
    };
    mutable std::mutex missing_parent_diag_mutex_;
    std::unordered_map<std::string, MissingParentDiagRateLimitState> missing_parent_diag_by_peer_;
    MissingParentDiagRateLimitState missing_parent_diag_global_;
    static constexpr uint32_t MISSING_PARENT_DIAG_WINDOW_SECONDS = 5;
    static constexpr uint32_t MISSING_PARENT_DIAG_BURST_PER_WINDOW = 2;
    static constexpr uint32_t MISSING_PARENT_DIAG_GLOBAL_WINDOW_SECONDS = 1;
    static constexpr uint32_t MISSING_PARENT_DIAG_GLOBAL_BURST_PER_WINDOW = 1;

    // Missing-parent request throttling (per parent hash)
    mutable std::mutex parent_request_mutex_;
    std::unordered_map<uint256, std::chrono::steady_clock::time_point> parent_request_by_hash_;
    static constexpr uint32_t PARENT_REQUEST_COOLDOWN_SECONDS = 2;

    // Helper methods for genesis initialization
    bool initializeGenesisInChainDB();

    // Phase C.3: Header validation helpers
    bool ValidateHeaderChain(const std::vector<BlockHeader>& headers, const std::string& peer_addr);
    bool ValidateProofOfWork(const BlockHeader& header);
    bool ValidateTimestamp(const BlockHeader& header);

    // Phase C.3 Phase 3: Block download scheduling
    void RequestBlocks(const std::vector<std::string>& block_hashes);
    bool AlreadyHaveBlock(const std::string& block_hash);
    bool ResetTrackedStallForBlock(const std::string& block_hash, const std::string& source);

    // Phase 44: Background validation helpers
    void BackgroundValidationWorker();  // Main validation loop (runs in thread)
    bool VerifyUTXOSetMatch();          // Verify UTXO sets match at snapshot height
    void OnBackgroundValidationComplete(bool success, const std::string& error);

    // Promote replay-proven history 1..base into ChainDB so the assumeutxo
    // exit gate (chaindb tip >= base) can fire: height index per block, undo
    // for the audited tail window, bulk coin-CF reconcile from the proven set,
    // tip-anchored markers from the engine state, then a durable tip at base.
    // Idempotent: safe to re-run after a crash (worker re-runs replay first).
    // Returns false (with error populated) on any write failure — caller
    // treats that as OPERATIONAL (retry next pass), never as snapshot-fatal.
    bool PromoteValidatedHistory(const assumeutxo::AssumeUtxoReplayEngine& engine,
                                 const std::vector<uint256>& canonical_hashes,
                                 std::string& error);

    // Forward-connect promotion bookkeeping (see PromoteValidatedHistory):
    // marker key for the current base, and whether it is already durable.
    std::string PromotionMarkerKey() const;
    bool PromotionArtifactsCommitted() const;

    // Phase 46: Pruning helpers
    bool PruneBlocksUpToHeight(uint32_t height);  // Execute pruning operation
    uint64_t GetBlockchainDiskUsage() const;      // Calculate current blockchain disk usage
    uint32_t GetMaxPrunableHeight() const;        // Calculate safe pruning limit
    void AutoPruneIfNeeded();                     // Automatic pruning based on disk usage

    // Phase C.1 v2: Orphan block handling helpers
    bool AddOrphanBlock(const Block& block, const std::string& peer_id);  // Add to orphan pool
    void ProcessOrphans(const std::string& parent_hash);  // Process orphans when parent arrives
    void RequestParentBlock(const uint256& parent_hash, const std::string& peer_id);  // Request missing parent
    bool ShouldEmitMissingParentDiag(const std::string& peer_id,
                                     uint32_t& suppressed_prev_peer_window,
                                     uint32_t& suppressed_prev_global_window);
    void LogMissingParentDiagRateLimited(const std::string& peer_id,
                                         const uint256& parent_hash,
                                         bool parent_received,
                                         bool parent_expected,
                                         bool synced);
    bool ShouldRequestParentNow(const uint256& parent_hash);
    ReplayMetadataRecoveryQueue replay_metadata_recovery_;
    // Accessed only under activation_mutex_; bounded with the transport queue.
    std::map<uint256, std::pair<std::string, ReplayMetadataRecoveryQueue::TimePoint>>
        replay_metadata_local_attempts_;
    std::atomic<bool> replay_metadata_retry_activation_{false};
    // Separate from CSN repair; all access is under activation_mutex_.
    std::optional<uint256> activation_parent_retry_candidate_;
    std::chrono::steady_clock::time_point activation_parent_retry_after_{};
    bool PumpActivationParentRetry(std::chrono::steady_clock::time_point now);  // true: brought more work

    bool EnsureCsnReplayMetadata(const CBlockIndex* index,
        const Block& block, const std::string& original_record,
        consensus::CsnReplayData& replay);
    bool RestoreReplayRepairParent(const CBlockIndex* index,
        consensus::UtreexoForest& scratch, std::string& error);
    bool VerifyAndPersistReplayMetadata(const CBlockIndex* index,
        const Block& block, const std::string& original_record,
        const consensus::BlockUtreexoData& proof,
        const consensus::UtreexoHash& root_after, bool require_batch_proof,
        std::string& error);

    std::mutex csn_replay_records_mutex_;
    std::shared_ptr<RuntimeBlockNotifications> runtime_block_notifications_;

};

} // namespace dinero
