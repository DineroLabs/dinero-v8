#pragma once
// Carries existing wallets from an older data folder into a new one, for
// recovery on a node that syncs the whole chain from the first block.
//
// A data folder that was started from an older snapshot cannot rebuild a
// wallet's history (docs/plans/2026-11-26-legacy-snapshot-wallet-recovery.md).
// The supported recovery is a separate full-history folder holding COPIES of
// the wallet files; the node there replays each wallet from the chain.
//
// Rules this file enforces:
//  - The source folder is only read. Nothing in it is created, changed,
//    checkpointed or deleted (the caller's data-folder lock, which every
//    node start already takes, is the one file touched there). Files are copied byte for byte (database plus
//    its -wal/-shm/-journal sidecars) and only the copies are opened.
//  - The copied registry keeps every wallet's row id (the P2MR store and the
//    Orchard state are bound to it) and has each path rewritten to the copy,
//    so the new node can never open, change or delete a file in the old folder.
//  - Any doubt refuses, with a stable reason code, before anything is copied.
//  - The target is marked as a recovery target. A node must not load a
//    snapshot into such a folder, and must not start while a copy is unfinished.
//
// The caller holds the data-folder locks of BOTH folders for the whole call,
// so no node is running on either.
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <string>
#include <vector>

namespace dinero::daemon {

// Free space a new folder must have before it is synced from the first block.
// Measured, not estimated: a recovery folder synced from the first block to
// block 189,053 (December 2026) never exceeded 8.3 GiB in total, and grew by
// about 0.1 GiB a day at the end. This is four times that size. (Long-lived
// data folders are far larger, about 195 GiB, but that is not what a new
// folder becomes; an earlier value of 220 GiB taken from them would have
// turned away most laptops for no reason.)
inline constexpr uint64_t kFullHistoryBytes = 32ull << 30;

// Marker file inside a data folder.
inline constexpr const char* kRecoveryTargetMarker = "wallet_recovery_target_v1";

struct AdoptionWallet {
    int64_t id = 0;
    std::string name;
    bool encrypted = false;       // needs one unlock on the new node (read from the wallet file)
    bool has_p2mr_store = false;
    bool has_notes_store = false;   // retired shielded pool notes (older wallets)
    bool has_private_accounts = false;  // current private (Orchard) accounts in the wallet file
    uint64_t bytes = 0;
};

struct AdoptionReport {
    // Empty when adoption is possible (or already done). Otherwise one of:
    //   source_missing, source_is_target, target_inside_source,
    //   source_inside_target, source_has_legacy_seed_file, source_linked_path,
    //   source_changed (the new folder holds a finished copy of this old
    //   folder, but the old folder's wallet list is no longer the one copied),
    //   source_registry_missing, source_registry_unreadable,
    //   source_registry_unknown, source_no_wallets, source_wallet_name_unsafe,
    //   source_wallet_file_missing, source_unregistered_wallet_file,
    //   source_has_swaps, source_has_pool_ledger,
    //   target_linked_path, target_has_wallets, target_other_source,
    //   target_not_writable, target_insufficient_space,
    //   copy_failed, verify_failed
    // and, from the command line wrapper only: bad_arguments, source_in_use,
    //   target_in_use, target_is_snapshot, source_private_accounts (the old
    //   folder was started from an Orchard snapshot: its private accounts
    //   follow that node's own event history and cannot be read elsewhere)
    std::string reason;
    std::string detail;           // file or wallet the reason is about; may be empty
    std::vector<AdoptionWallet> wallets;
    bool target_has_chain = false;     // a chain database already exists there
    bool recovery_target = false;      // marked as a recovery target
    bool already_adopted = false;      // a finished adoption from this same source
    bool has_hd_seed = false;          // the data-folder-wide seed store is carried too
    size_t descriptor_files = 0;       // imported descriptor wallet files carried too
    size_t empty_rows = 0;             // registry rows that never had a wallet file (see wallet_adoption.cpp)
    size_t left_behind = 0;            // files in wallets/ that are passed over, not copied (see wallet_adoption.cpp)
    uint64_t required_free_bytes = 0;
    uint64_t target_free_bytes = 0;
    bool Ok() const { return reason.empty(); }
};


// "" when the two folders are separate places; otherwise source_is_target,
// target_inside_source or source_inside_target. Touches nothing, takes no
// lock: callers ask this before locking either folder, because a lock file
// created in a new folder that lies inside the old one would itself be a
// change to the old folder.
std::string AdoptionPathConflict(const std::filesystem::path& source, const std::filesystem::path& target);

// Read-only on BOTH folders: creates nothing, not even the target folder.
// `full_history_bytes` is what an empty target must have free for the chain
// itself; tests pass a small value.
AdoptionReport InspectWalletAdoption(const std::filesystem::path& source,
                                     const std::filesystem::path& target,
                                     uint64_t full_history_bytes = kFullHistoryBytes);

// Copies and verifies. Safe to run again: a finished adoption from the same
// source reports already_adopted; an unfinished one is redone from scratch.
AdoptionReport AdoptWallets(const std::filesystem::path& source,
                            const std::filesystem::path& target,
                            uint64_t full_history_bytes = kFullHistoryBytes);

// "unfinished" while a copy is in progress or was interrupted, "complete"
// after a finished adoption, "" when the folder is not a recovery target.
std::string RecoveryTargetState(const std::filesystem::path& datadir);

// The caller holds the directory lock. Inspect a private copy including
// SQLite journals. Throws if an empty registry cannot be verified.
bool WalletRegistryHasRows(const std::filesystem::path& registry);

// Offline desktop preflight only. A positive result is a reason to rebuild
// history in a different folder only after checking ChainDB's READY layout.
// Never authorizes importing, tagging or removing the original database.
bool HasUnstampedShieldedRows(const std::filesystem::path& cache);

// Machine-readable lines for the desktop app. First line is the format version.
void PrintAdoptionReport(std::ostream& out, const AdoptionReport& report, bool adopted);

} // namespace dinero::daemon
