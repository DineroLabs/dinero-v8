#pragma once
#include "daemon/runtime_block_outbox.h"
#include "wallet/runtime_recovery_limits.h"
#include <optional>
#include <stdexcept>
#include <memory>
#include <string>
#include <functional>
#include <map>
#include <vector>
#include "wallet/wallet_manager.h"

namespace dinero {
namespace wallet { class OrchardCatalogCapture; }
class UTXOIndex;
class WalletManager;
class RuntimeWalletOriginProjection;
class RuntimeWalletCoverageProjection;
class RuntimeWalletBalanceSnapshot;
struct RuntimeIndexProgress {
    RuntimeOutboxCursor cursor;
    uint256 origin_hash, tip_hash;
    uint32_t origin_height = 0, tip_height = 0;
};
// Owns real UTXOIndex effects and one progress row in its SQLite transaction.
// The event MUST come from the selected service's checked delivery reader.
// This receipt covers only this index after the source origin, not historical
// baseline completeness, other wallet stores or all-consumer readiness.
class RuntimeIndexDelivery {
public:
    // Pins the selected wallet and durably establishes its database binding
    // before touching the index. Source acquisition precedes this call; the
    // caller captures the intended session before releasing wallet ownership.
    static std::optional<RuntimeIndexProgress> ReadForWallet(WalletManager&, UTXOIndex&, uint64_t expected_session);
    static RuntimeIndexProgress ApplyForWallet(WalletManager&, UTXOIndex&, uint64_t expected_session, const RuntimeOutboxEvent&);
    // Full-archive v3 only. Reconciles one wallet's proved rows and seals its
    // own receipt; no legacy global rows or receipt are read. This is INDEX
    // progress only. The coordinator must commit ordinary coverage second.
    // Chainstate owns its activation lock before entering this call, then the
    // caller's callback verifies the selected source and invokes the
    // supplied commit closure while still holding its selected-source lock.
    // Returning without invoking commit rolls back the index transaction.
    using V3SourceCommit = std::function<void(const std::function<void()>& commit_under_source_lock)>;
    static RuntimeIndexProgress ReconcileCoverageV3(WalletManager&, UTXOIndex& metadata_index,
        const RuntimeWalletCoverageProjection&,const V3SourceCommit& source_commit);
    // With `other_scripts` a receipt over another set of this wallet's scripts is
    // read too, and reported there. Without it, it is refused.
    static std::optional<RuntimeIndexProgress> ReadForWalletV3(WalletManager&, UTXOIndex& metadata_index,
        uint64_t expected_session,bool* other_scripts = nullptr);
    static std::optional<RuntimeIndexProgress> ReadForWalletV3(UTXOIndex& metadata_index,
        WalletManager::DatabaseLease& current_lease,bool* other_scripts = nullptr);
    // Removes this wallet's rows and receipt, and no other wallet's. The next
    // coverage reads them from the chain again.
    static void ForgetWalletV3(WalletManager&,UTXOIndex& metadata_index,uint64_t expected_session);
    // For a wallet that was not certified on this index so far: nothing unless
    // the index has a receipt or rows of it. Then the scripts of those rows that
    // the wallet file has no address for, as UnknownScripts gives them.
    static std::optional<std::map<std::vector<uint8_t>,std::string>> RowsBeforeEnrollmentV3(
        WalletManager&,UTXOIndex& metadata_index,uint64_t expected_session);
    // The scripts of the index rows that the wallet file has no address for,
    // each with the path that its row names. Nothing about them is proved here.
    static std::map<std::vector<uint8_t>,std::string> UnknownScripts(UTXOIndex&);
    // Applies one checked typed event to the selected wallet's v3 index only.
    // Ordinary delivery follows in a separate commit; a retry recognizes an
    // already-applied exact event without borrowing another wallet's receipt.
    static RuntimeIndexProgress ApplyForWalletV3(WalletManager&,UTXOIndex& metadata_index,
        uint64_t expected_session,const RuntimeOutboxEvent&,const V3SourceCommit& source_commit);
private:
    friend struct RuntimeIndexDeliveryTestAccess;
    friend class RuntimeOrdinaryDelivery;
    static void WithCurrentV3Receipt(WalletManager::DatabaseLease&,UTXOIndex& metadata_index,
        const RuntimeWalletCoverageProjection&,const uint256& index_scripts,const std::function<void()>& publish);
    // #939 phase 2: retire exactly the pre-extension index receipt of a native
    // wallet whose pool extension is in flight (see the definition).
    static void RetireReceiptForNativePoolExtensionV3(WalletManager&,UTXOIndex& metadata_index,
        const RuntimeWalletOriginProjection&);
    using HistoricalScripts = std::map<std::vector<uint8_t>,std::string>;
    static bool CoverageRequired(UTXOIndex&,const std::string&,const HistoricalScripts* = nullptr);
    static void ReconcileCoverage(UTXOIndex&,const RuntimeWalletCoverageProjection&,
        const std::function<void()>& finish,const std::function<void()>& source_before_commit);
    static void CheckCoverageImportedCohort(UTXOIndex&,const RuntimeWalletOriginProjection&);
    static void WithCoverageBalance(UTXOIndex&,const RuntimeWalletCoverageProjection&,
        const std::function<void()>& capture);
    static void CheckIncrementalRows(UTXOIndex&,const RuntimeWalletCoverageProjection&);
    static void CaptureOriginDomain(UTXOIndex&,RuntimeWalletOriginProjection&);
    static void CheckOriginDomain(UTXOIndex&,const RuntimeWalletOriginProjection&);
    static std::optional<RuntimeIndexProgress> Read(UTXOIndex&, const std::string& wallet_identity, const HistoricalScripts* = nullptr);
    static RuntimeIndexProgress Apply(UTXOIndex&, const std::string& wallet_identity,
                                      const RuntimeOutboxEvent&, const RuntimeWalletOriginProjection* origin = nullptr, const std::function<void()>& finish = {}, const HistoricalScripts* = nullptr,
                                      const RuntimeWalletCoverageProjection* previous = nullptr,
                                      const RuntimeWalletCoverageProjection* next = nullptr,const std::function<void()>& source_before_commit = {});
};
// Ordinary wallet UTXOs/history and their source progress share the selected
// wallet SQLite transaction. This is independent of the index/account receipts:
// a coordinator must reconcile every store before declaring wallet readiness.
// Acquire the selected checked source before this call. Initial adoption does
// not certify the pre-origin baseline or key ownership.
// Thrown only by ReconcileLegacyTransparentCoverageV3 when the checked tip
// proves the wallet's rows can never reconcile (see
// WalletManager::LegacyReconcileRefusal). Every other reconcile failure stays
// a plain std::runtime_error and remains retryable.
class LegacyReconcileRefused final : public std::runtime_error {
public:
    explicit LegacyReconcileRefused(WalletManager::LegacyReconcileRefusal value)
        : std::runtime_error(value.Message()), refusal(std::move(value)) {}
    WalletManager::LegacyReconcileRefusal refusal;
};

// Thrown by ReconcileLegacyTransparentCoverageV3 when it must wait
// (retryable): "node_behind" (the node does not know it is at the checked
// tip; reported when both apply) or "rows_above_tip".
class LegacyReconcileWaiting final : public std::runtime_error {
public:
    explicit LegacyReconcileWaiting(std::string why)
        : std::runtime_error("Coverage v3 ordinary rows above the checked tip"), reason(std::move(why)) {}
    std::string reason;
};

class RuntimeOrdinaryDelivery {
    friend struct RuntimeOriginProjectionTestAccess;
    static WalletManager::BalanceSummary ReadCoverageBalance(WalletManager&,UTXOIndex&,
        const RuntimeWalletCoverageProjection&,const wallet::OrchardCatalogCapture&,
        const std::string& expected_wallet,const std::function<void()>& source_before_capture);
    static RuntimeIndexProgress Apply(WalletManager&,uint64_t,const RuntimeOutboxEvent&,const RuntimeWalletOriginProjection*);
    static RuntimeIndexProgress ApplyInTransaction(WalletManager&,WalletManager::DatabaseLease*,const std::string&,
        const RuntimeOutboxEvent&,const RuntimeWalletOriginProjection*);
public:
    // Producer-facing capture/check/adopt/advance surface. None of these trust
    // their caller: every one re-reads and reauthenticates the wallet and
    // index owners it touches against the projections it is handed, in its
    // own transaction, and throws on any divergence.
    static std::unique_ptr<RuntimeWalletOriginProjection> CaptureOriginDomain(WalletManager&,uint64_t,UTXOIndex* = nullptr,
        bool existing_identity_only = false,size_t material_limit_bytes = kWalletRecoveryMaterialLimitBytes);
    static void CheckOriginDomain(WalletManager&,const RuntimeWalletOriginProjection&,UTXOIndex* = nullptr);
    static void AdoptOrigin(WalletManager&,UTXOIndex&,const RuntimeWalletOriginProjection&);
    // Capture and restore before the producer takes its selected-source lock.
    // ReconcileCoverage reauthenticates the captured bytes in the write owner.
    static std::unique_ptr<wallet::OrchardCatalogCapture> PrepareCoverage(
        WalletManager&,const RuntimeWalletCoverageProjection&);
    static void ReconcileCoverage(WalletManager&,UTXOIndex&,const RuntimeWalletCoverageProjection&,
        const wallet::OrchardCatalogCapture&,const std::function<void()>& source_before_commit = {});
    // Full archival wallets created before the Orchard delivery identity was
    // introduced have no Orchard account inventory to authenticate. Rebuild
    // only their transparent stores from the checked historical+typed source;
    // the durable migration class keeps Orchard consumers closed.
    static void ReconcileLegacyTransparentCoverage(WalletManager&,UTXOIndex&,
        const RuntimeWalletCoverageProjection&,const std::function<void()>& source_before_commit);
    // Full-archive v3 only. The index receipt commits first under its wallet
    // identity; the ordinary wallet and completion marker commit second. A
    // crash between them leaves Pending and resumes from proved source bytes.
    // Chainstate owns its activation lock before entering this call; this
    // preserves the established activation -> wallet -> index lock order.
    // source_behind_headers: the node does not know it is at the checked tip
    // (best header above it or unknown, or no peer height at or below it), so
    // a row the chain does not show yet may simply not be synced. Only when it
    // is false are never-confirmed sends cancelled.
    static void ReconcileLegacyTransparentCoverageV3(WalletManager&,UTXOIndex& metadata_index,
        const RuntimeWalletCoverageProjection&,const RuntimeIndexDelivery::V3SourceCommit& source_commit,
        bool source_behind_headers=false);
    // #939 native variant (Orchard-owner wallets, native class column). Same
    // two-phase commit as the legacy V3 writer. It also captures the Orchard
    // ownership inventory before the index commit and re-authenticates it in
    // the ordinary commit, and checks that Orchard and ordinary reservations
    // neither overlap nor fall outside proved history. Marks native complete;
    // never touches the legacy class column.
    static void ReconcileNativeTransparentCoverageV3(WalletManager&,UTXOIndex& metadata_index,
        const RuntimeWalletCoverageProjection&,const RuntimeIndexDelivery::V3SourceCommit& source_commit);
    // Strict classification: only BOTH genuinely absent is the Orchard-only
    // composition. Invalidated/corrupt/one-store partial coverage throws.
    static std::optional<std::pair<RuntimeIndexProgress,RuntimeIndexProgress>> ExistingCoverage(
        WalletManager&,UTXOIndex&,uint64_t);
    static RuntimeIndexProgress AdvanceCoverage(WalletManager&,UTXOIndex&,const RuntimeWalletCoverageProjection&,
        const wallet::OrchardCatalogCapture&,const std::function<void()>& source_before_commit);
    // Read-only classification of missing/invalidated/script-changed receipts.
    // Corrupt metadata and unavailable reads throw; they are not a reset flag.
    static bool CoverageRequiredForWallet(WalletManager&,UTXOIndex&,uint64_t session);
    static std::optional<RuntimeIndexProgress> ReadForWallet(WalletManager&, uint64_t expected_session);
    // Where the wallet's receipt stands in the record it was written from, also
    // when its scripts changed since. Forgetting it requires coverage again.
    static std::optional<RuntimeIndexProgress> ReadPlace(WalletManager&, uint64_t expected_session);
    static void ForgetPlace(WalletManager&, uint64_t expected_session);
    static RuntimeIndexProgress ApplyForWallet(WalletManager&, uint64_t expected_session, const RuntimeOutboxEvent&);
    // One owned read of the covered balance, minted as an immutable snapshot.
    // Same read and source fence as the private summary read; the fence runs
    // again after the read and the snapshot's cursor/tip come from the given
    // coverage, never from the caller. Only this read mints the snapshot.
    static std::shared_ptr<const RuntimeWalletBalanceSnapshot> ReadCoverageBalanceSnapshot(
        WalletManager&,UTXOIndex&,const RuntimeWalletCoverageProjection&,
        const wallet::OrchardCatalogCapture&,const std::string& expected_wallet,
        const std::function<void()>& source_before_capture);
};
} // namespace dinero
