#pragma once
#include "orchard_wallet.h"
#include <optional>
struct sqlite3;
namespace dinero::wallet { class OrchardAccountDelivery; }
namespace dinero::orchard {
struct WalletStorageIdentity {
    WalletNetwork network;
    Hash genesis;
    Hash wallet_id; // Stable opaque wallet identifier, not a note identifier.
    uint32_t account;
};
struct LoadedWalletState { uint64_t revision; WalletStateBytes state; };
// Borrows the existing wallet SQLite connection. Caller holds the wallet lock
// and owns its lifetime. Never opens a datadir, commits, rolls back the outer
// transaction or publishes memory. Require durable SQLite mode and an outer
// transaction for schema/write calls. Seed is from the unlocked wallet.
// Existing encrypted snapshots may be authenticated on a read-only main
// connection; every schema/write call still requires a writable connection.
class WalletSnapshotStore {
public:
    // Recovery is encrypted, resumable staging, NOT an admitted wallet owner.
    // Its table names differ; ciphertext identity stays identical so the
    // service can atomically adopt fully verified tables without rewriting a
    // history-sized set under the selected-chain lock.
    enum class Scope { Active, Recovery, DineroTransactions };
    static constexpr size_t kMaxStateBytes=WalletStateBytes::kMaxBytes;
    static void InitializeSchemaUnderTransaction(sqlite3*,Scope=Scope::Active);
    WalletSnapshotStore(sqlite3*,WalletStorageIdentity,std::span<const uint8_t> seed,Scope=Scope::Active);
    ~WalletSnapshotStore();
    WalletSnapshotStore(const WalletSnapshotStore&)=delete;
    WalletSnapshotStore& operator=(const WalletSnapshotStore&)=delete;
    [[nodiscard]] std::optional<LoadedWalletState> Read()const;
    // Replace the ENTIRE shielded wallet snapshot in the caller's transaction
    // alongside its ordinary wallet records. Revision0 means absent. Return is
    // a staged revision, not durable success. Publish only after outer commit.
    [[nodiscard]] uint64_t StageReplace(uint64_t expected_revision,const WalletStateBytes&);
    // Retain the authenticated previous revision and replace the current state
    // in the same caller-owned transaction. Retained revisions are immutable;
    // missing history is an error, never permission to invent a parent scan.
    // Existing non-retaining writers remain readable but may leave gaps.
    [[nodiscard]] uint64_t StageReplaceRetaining(uint64_t expected_revision,const WalletStateBytes&);
    [[nodiscard]] LoadedWalletState ReadRetained(uint64_t revision) const;
private:
    friend class dinero::wallet::OrchardAccountDelivery;
    // Only uncertified recovery scratch may cut its old undo tail. The active
    // store's immutable retention contract is unchanged. Caller authenticated
    // the kept lineage and cuts its oldest parent to zero before adoption.
    void PruneRecovery(const std::vector<uint64_t>& keep,uint64_t cut,const WalletStateBytes*);
    // v8.2.4 active retention bound. Same shape recovery adoption already
    // installs in the active namespace: keep at most the 256-parent linked
    // window (every kept row authenticated BEFORE any delete), delete this
    // owner's other retained rows, and re-seal `cut` (a kept revision) with
    // its parent link cut to zero. Requires the caller's durable transaction.
    // An empty keep (current has no parent link) authenticates and deletes
    // every retained row of this owner. Never touches another owner's rows
    // or the current snapshot.
    void PruneActive(const std::vector<uint64_t>& keep,uint64_t cut,const WalletStateBytes*);
    std::vector<uint8_t> AssociatedData(uint64_t revision)const;
    std::vector<uint8_t> Seal(uint64_t revision,std::span<const uint8_t>)const;
    WalletStateBytes Open(uint64_t revision,std::span<const uint8_t>)const;
    sqlite3* const db_;
    const WalletStorageIdentity identity_;
    const Scope scope_;
    std::array<uint8_t,32> key_{};
};
} // namespace dinero::orchard
