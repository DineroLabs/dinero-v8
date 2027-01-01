#include "daemon/prebase_marker_refusal.h"
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
#include "daemon/orchard_reindex.h"
#include "daemon/orchard_snapshot_store.h"
#endif
#include "pool/wallet_payment_backend.h"
#include "util/hex.h"
#include "daemon/orchard_network_block.h"
#include "daemon/datadir_guard.h"
#include "daemon/wallet_adoption.h"
#include "daemon/utreexo_tx_reader.h"
#include "daemon/utreexo_tx_payload.h"
#include "daemon/utreexo_block_payload.h"
#include "consensus/csn_replay_data.h"
#include "daemon/daemon_app.h"
#include "wallet/runtime_replay_spool.h"
#include "daemon/reopen_candidate_journal.h"
#include "storage/orchard_storage_mode.h"
#include "storage/orchard_snapshot_base.h"
#include "daemon/runtime_delivery_worker.h"
#include "daemon/runtime_notification_composition.h"
#include "consensus/orchard_profile.h"
#include "consensus/orchard_snapshot_profile.h"
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
#include "consensus/orchard_snapshot.h"
#endif
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#include "daemon/chainstate_recovery_marker.h"
#include "daemon/orchard_storage_upgrade.h"
#include "daemon/orchard_light_node_notice.h"
#include "daemon/header_seed_resolver.h"
#include "daemon/header_peer_id.h"
#include "daemon/p2p_header_parser.h"
#include "daemon/header_metadata_recovery.h"
#include "daemon/block_request_peer_order.h"
#include "daemon/undo_rebuild_orchestrator.h"  // Commit #5: --rebuild-undo-range
#include "daemon/config.h"  // Phase 8: For GetConfig()
#include "daemon/services/logger_service.h"
#include "daemon/services/config_service.h"
#include "daemon/services/chainstate_service.h"
#include "daemon/services/mempool_service.h"
#include "daemon/services/block_ingress_service.h"  // Step 5: IBlockIngress implementation
#include "dinero/daemon/block_acceptor.h"
#include "daemon/services/wallet_service.h"
#include "wallet/hd_wallet.h"
#include "wallet/wallet_worker.h"
#include "vault/vault_runtime.h"
#include "daemon/services/p2p_service.h"
#include "daemon/services/rpc_service.h"
#include "daemon/services/mining_service.h"
#include "daemon/services/metrics_service.h"
#include "daemon/services/swap_service.h"
#include "daemon/utreexo_proof_mode.h"
#include "daemon/block_relay_manager.h"  // Phase G.2: Block propagation
#include "daemon/tx_relay_manager.h"
#include "daemon/relay_transaction_reader.h"  // Phase G.3: Mempool relay
#include "mempool/tx_orphan_pool.h"  // Transaction orphan pool
#include "network/bridge_node.h"  // Phase P.2: Utreexo proof generation for stateless clients
#include "network/stateless_node.h"  // Phase P.3: CSN block+proof validation
#include "network/utreexo_messages.h"  // Phase P.3: UtreexoProofMessage for CSN validation
#include "network/types.h"  // ServiceFlags capability gating for proof-serving requests
#include "consensus/adapters/wallet_utxo_adapter.h"  // v2.2.0: UTXO adapter for consensus interface
#include "mining/block_assembler.h"  // Phase C: Block template assembly
#include "daemon/services/peer_scoring_service.h"  // Phase 5D: DoS protection
#include "daemon/services/headers_sync_service.h"  // Phase 5A: Headers-first sync
#include "daemon/services/compact_block_service.h"  // Phase 5B: Compact blocks
#include "daemon/services/address_manager_service.h"  // Phase 5C: Address manager
#include "daemon/services/rbf_policy_service.h"  // Phase 5E: RBF policy
#include "daemon/services/prune_service.h"  // Phase 34.8: Block pruning
#include "consensus/pow_consensus_engine.h"  // Phase 2: Consensus engine
#include "ipc/oracles/chain_oracle_client.h"  // Phase 9.2: Chain oracle for lightningd
#include "ipc/oracles/time_oracle_client.h"   // Phase 9.2: Time oracle for lightningd
#include "ipc/oracles/transaction_oracle_client.h"  // Phase 9.2: Transaction oracle for lightningd
#include "ipc/watch_registration_server.h"  // Phase 9.3: Bidirectional oracle communication
// Phase 39: chain_manager.h deleted (ChainManager removed)
#include "consensus/chainparams.h"  // Chainparams for genesis workaround
#include "consensus/consensus.hpp"  // Consensus parameters (difficulty floor logging)
#include "consensus/validation_mode.h"  // Phase 8: Stateless validation mode
#include "consensus/chainstate_guard.h"  // Phase 6B: Thread-safe UTXO access
#include "consensus/reindexer.h"  // Blockchain reindex functionality
#include "wallet/utxo_index.h"    // For clearing stale reorg_in_progress marker after reindex
#include "wallet/wallet_index_v3_schema.h"
#include "consensus/parallel_block_validator.h"  // Phase 6B: Parallel validation
#include "consensus/validation_queue.h"  // Phase 6B: ValidationQueue wiring
#include "consensus/cpu_budget_monitor.h"  // Phase E.2.d / E.3.1: CPU budget monitoring
#include "consensus/startup_validator.h"  // Phase E.1: Startup consistency validation
#include "consensus/header_sync_p2p.h"  // Phase N.3: Header sync P2P integration
#include "consensus/header_chain.h"  // Phase N.3: Header chain selector
#include "consensus/header_store.h"  // Phase N.3: Header storage
#include "consensus/active_chain_ancestry.h"
#include "consensus/block_download_scheduler.h"  // Phase N.4: Block download scheduler
#include "consensus/csn_accept_window.h"  // #384: CSN cursor-to-tip reconcile
#include "consensus/proof_gossip.h"  // Phase 9.3: Proof availability gossip
#include "p2p/block_download_scheduler.h"  // Phase G: Parallel block download
#include "consensus/block_lifecycle.h"  // Phase P.2: BLOCK_HAVE_DATA flag
#include "consensus/utreexo_delta_codec.h"
#include "common/serialization.h"  // Phase N: Block deserialization
#include "primitives/transaction.h"  // Pool payout callback tx decode + txid
#include "common/crash_injection.h"
#include "common/startup.h"
#include <sstream>  // P2P sync fix: For parsing pipe-separated headers
#include "storage/archival_block_reader.h"
#include "storage/forest_restore.h"
#include "storage/chain_db.h"  // ONE DB: Direct ChainDB construction
#include "storage/block_storage.h"  // Block storage for reindex operation
#include "storage/disk_space_monitor.h"  // Phase E.2.b: Disk space monitoring
#include "p2p/network_limits_monitor.h"  // Phase E.2.c: Network limits monitoring
#include "common/status.h"  // ONE DB: Status enum
#include "daemon/genesis_init.hpp"  // Genesis initialization
#include "common/logger.h"
#include "common/production_logger.h"  // Logger dependency injection
#include "common/json_logger.h"  // Per-service JSON logging
#include "common/logger_router.h"  // Unified log aggregator
#include "rpc/methods_pool.h"  // Pool accounting RPC feature gate
#include "pool/pool_manager.h"  // Pool accounting manager (worker/share ingress)
// Optional services
#include "rpc/event_bus.h"
#include "bridge/fiat_bridge_manager.h"
#include "p2p/marketplace_manager.h"
#include "p2p/escrow_manager.h"
// NOTE: Stratum server removed from dinerod - use separate dinero-stratum binary
// #include "stratum/stratum_server.h"  // Stratum V1 mining server
// #include "stratum/ssl_cert_generator.h"  // P4: SSL certificate generation
#include "daemon/ws_globals.h"  // Phase 3F: WebSocket subscription manager (g_subscriptions)
// Phase 3: Lightning moved to separate process (lightningd)
// #include "lightning/lightning_service.h"  // NO LONGER USED - Lightning is external
#ifndef DISABLE_GRPC
#include "grpc/grpc_server.h"  // Phase 3: gRPC server for Lightning wallet API (dev mode only)
#endif
#include "grpc/socket_wallet_server.h"  // Phase 5: Socket wallet server (always enabled)
#include <iostream>
#include <fstream>  // Phase F.2: Mining state persistence
#include <atomic>
#include <cassert>
#include <algorithm>
#include <random>
#include <cctype>
#include <map>
#include <mutex>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <iomanip>

namespace dinero {

// ============================================================================
// Phase N: Helper Functions for Message Parsing
// ============================================================================

namespace {

std::filesystem::path ReindexPromotionJournalPath(const std::filesystem::path& data_dir_path);

void RequireUnlinkedWalletV3StartupPath(const std::filesystem::path& path,
                                        bool directory, bool optional = false) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (optional && (error == std::errc::no_such_file_or_directory ||
                     (!error && status.type() == std::filesystem::file_type::not_found)))
        return;
    if (error || std::filesystem::is_symlink(status) ||
        (directory ? !std::filesystem::is_directory(status) :
                     !std::filesystem::is_regular_file(status)))
        throw std::runtime_error("Wallet index v3 startup refuses missing or linked path: " + path.string());
    if (!directory) {
        const auto links = std::filesystem::hard_link_count(path, error);
        if (error || links != 1)
            throw std::runtime_error("Wallet index v3 startup refuses hardlinked file: " + path.string());
    }
}

// The datadir lock pins the root, not its descendants. Check the actual v3
// paths and chain source before ordinary startup opens either database for
// writes. This mirrors the offline v2-to-v3 upgrade's source preflight, but
// never upgrades or repairs a source during normal startup.
void RequireFullArchiveWalletV3StartupSource(const std::filesystem::path& datadir,
                                             const std::filesystem::path& chain_path,
                                             const std::filesystem::path& index_path) {
    const auto blockchain = chain_path.parent_path();
    RequireUnlinkedWalletV3StartupPath(blockchain, true);
    RequireUnlinkedWalletV3StartupPath(chain_path, true);
    RequireUnlinkedWalletV3StartupPath(index_path, false);
    for (const auto* suffix : {"-wal", "-shm", "-journal"}) {
        auto sidecar = index_path;
        sidecar += suffix;
        RequireUnlinkedWalletV3StartupPath(sidecar, false, true);
    }
    if (!storage::OrchardHandoffControlsAbsent(blockchain))
        throw std::runtime_error("Wallet index v3 startup refuses an activation handoff");
    if (std::filesystem::exists(ReindexPromotionJournalPath(datadir)))
        throw std::runtime_error("Wallet index v3 startup refuses interrupted reindex promotion");

    ChainDB source;
    const auto opened = source.initReadOnlyForWalletIndexMaintenance(chain_path);
    if (opened != Status::Ok)
        throw std::runtime_error(std::string("Wallet index v3 startup requires existing full ChainDB: ") +
                                 StatusToString(opened));
    const auto genesis = source.getBlockHashByHeight(0);
    if (!genesis.ok() || genesis.value() != uint256::FromHexUnsafe(Params().genesis_hash))
        throw std::runtime_error("Wallet index v3 startup chain genesis does not match selected network");
    storage::RequireFullOrchardStorage(source);
    if (storage::ReadOrchardSnapshotBase(source))
        throw std::runtime_error("Wallet index v3 startup refuses a snapshot source");
    if (const auto refusal = PreBaseMarkerRefusal(source.getPreBaseCoinSetBase(), "startup"))
        throw std::runtime_error(*refusal);
    const auto prune_height = source.getPruneHeight();
    if (!prune_height.ok() || prune_height.value() != 0)
        throw std::runtime_error("Wallet index v3 startup requires unpruned block storage");
    if (WalletIndexHasImportedSnapshotMarkerReadOnly(index_path))
        throw std::runtime_error("Wallet index v3 startup refuses imported wallet snapshot state");
    (void)RequireFullArchiveWalletIndexV3(index_path);
}

// Helper: Convert bytes to hex string
std::string BytesToHex(const std::vector<uint8_t>& bytes) {
    static const char hex_chars[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (uint8_t byte : bytes) {
        result.push_back(hex_chars[byte >> 4]);
        result.push_back(hex_chars[byte & 0x0F]);
    }
    return result;
}

// Helper: Convert hex string to bytes
static std::vector<uint8_t> HexToBytes(const std::string& hex) {
    std::vector<uint8_t> bytes;
    bytes.reserve(hex.size() / 2);
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        char* end_ptr = nullptr;
        long val = std::strtol(hex.substr(i, 2).c_str(), &end_ptr, 16);
        bytes.push_back(static_cast<uint8_t>(val));
    }
    return bytes;
}

using ShutdownClock = std::chrono::steady_clock;

void LogShutdownPhase(const char* phase,
                      const ShutdownClock::time_point& start,
                      const std::string& detail = {}) {
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(ShutdownClock::now() - start).count();
    std::cout << "[ShutdownPhase] phase=" << phase
              << " elapsed_ms=" << elapsed_ms;
    if (!detail.empty()) {
        std::cout << " detail=\"" << detail << "\"";
    }
    std::cout << std::endl;
}

using consensus::SerializeCsnReplayData;

std::string SanitizeHeaderStoreReason(const std::string& reason) {
    std::string sanitized;
    sanitized.reserve(reason.size());

    bool last_was_dash = false;
    for (unsigned char ch : reason) {
        if (std::isalnum(ch)) {
            sanitized.push_back(static_cast<char>(std::tolower(ch)));
            last_was_dash = false;
        } else if (!last_was_dash) {
            sanitized.push_back('-');
            last_was_dash = true;
        }
    }

    while (!sanitized.empty() && sanitized.front() == '-') {
        sanitized.erase(sanitized.begin());
    }
    while (!sanitized.empty() && sanitized.back() == '-') {
        sanitized.pop_back();
    }

    if (sanitized.empty()) {
        sanitized = "schema-recovery";
    }
    if (sanitized.size() > 48) {
        sanitized.resize(48);
    }
    return sanitized;
}

std::string HeaderStoreBackupTimestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm local_tm{};
#if defined(_WIN32)
    localtime_s(&local_tm, &now);
#else
    localtime_r(&now, &local_tm);
#endif

    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y%m%d-%H%M%S", &local_tm);
    return buffer;
}

std::filesystem::path BuildHeaderStoreBackupPath(const std::filesystem::path& headers_path,
                                                 const std::string& reason) {
    const std::string stem = headers_path.filename().string() +
                             ".backup-" + HeaderStoreBackupTimestamp() +
                             "-" + SanitizeHeaderStoreReason(reason);
    std::filesystem::path candidate = headers_path.parent_path() / stem;

    std::error_code ec;
    for (int suffix = 1; std::filesystem::exists(candidate, ec) && !ec; ++suffix) {
        candidate = headers_path.parent_path() /
                    (stem + "-" + std::to_string(suffix));
    }

    return candidate;
}

struct ReindexPromotionJournalEntry {
    std::string label;
    std::filesystem::path live_path;
    std::filesystem::path temp_path;
    std::filesystem::path backup_path;
    bool sqlite_sidecars{false};
};

std::filesystem::path ReindexPromotionJournalPath(const std::filesystem::path& data_dir_path) {
    return data_dir_path / "blockchain" / "reindex_promotion.marker";
}

bool RenameIfExists(const std::filesystem::path& from,
                    const std::filesystem::path& to,
                    std::error_code& ec) {
    if (!std::filesystem::exists(from, ec) || ec) {
        ec.clear();
        return true;
    }
    std::filesystem::rename(from, to, ec);
    return !ec;
}

bool WriteReindexPromotionJournal(const std::filesystem::path& journal_path,
                                  const std::vector<ReindexPromotionJournalEntry>& entries,
                                  std::string* error) {
    std::error_code ec;
    std::filesystem::create_directories(journal_path.parent_path(), ec);
    if (ec) {
        if (error) {
            *error = "create-directories: " + ec.message();
        }
        return false;
    }

    std::ofstream out(journal_path, std::ios::trunc);
    if (!out) {
        if (error) {
            *error = "open-journal-for-write";
        }
        return false;
    }

    for (const auto& entry : entries) {
        out << std::quoted(entry.label) << '\t'
            << (entry.sqlite_sidecars ? 1 : 0) << '\t'
            << std::quoted(entry.live_path.string()) << '\t'
            << std::quoted(entry.temp_path.string()) << '\t'
            << std::quoted(entry.backup_path.string()) << '\n';
    }

    out.flush();
    if (!out) {
        if (error) {
            *error = "flush-journal";
        }
        return false;
    }

    return true;
}

bool ReadReindexPromotionJournal(const std::filesystem::path& journal_path,
                                 std::vector<ReindexPromotionJournalEntry>* entries,
                                 std::string* error) {
    std::ifstream in(journal_path);
    if (!in) {
        if (error) {
            *error = "open-journal-for-read";
        }
        return false;
    }

    std::vector<ReindexPromotionJournalEntry> parsed;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) {
            continue;
        }
        std::istringstream iss(line);
        ReindexPromotionJournalEntry entry;
        int sqlite_sidecars = 0;
        std::string live_path;
        std::string temp_path;
        std::string backup_path;
        if (!(iss >> std::quoted(entry.label) >> sqlite_sidecars >>
              std::quoted(live_path) >> std::quoted(temp_path) >> std::quoted(backup_path))) {
            if (error) {
                *error = "parse-journal-line";
            }
            return false;
        }
        entry.sqlite_sidecars = sqlite_sidecars != 0;
        entry.live_path = live_path;
        entry.temp_path = temp_path;
        entry.backup_path = backup_path;
        parsed.push_back(std::move(entry));
    }

    if (entries) {
        *entries = std::move(parsed);
    }
    return true;
}

void RemoveSqliteSidecars(const std::filesystem::path& base_path, std::error_code& ec) {
    std::filesystem::remove(base_path.string() + "-wal", ec);
    ec.clear();
    std::filesystem::remove(base_path.string() + "-shm", ec);
    ec.clear();
}

bool RenameSqliteSidecarsIfPresent(const std::filesystem::path& from_base,
                                   const std::filesystem::path& to_base,
                                   std::error_code& ec) {
    if (!RenameIfExists(from_base.string() + "-wal", to_base.string() + "-wal", ec)) {
        return false;
    }
    if (!RenameIfExists(from_base.string() + "-shm", to_base.string() + "-shm", ec)) {
        return false;
    }
    return true;
}

bool RecoverInterruptedReindexPromotion(const std::filesystem::path& data_dir_path,
                                        std::string* error) {
    const auto journal_path = ReindexPromotionJournalPath(data_dir_path);
    if (!std::filesystem::exists(journal_path)) {
        return true;
    }

    std::vector<ReindexPromotionJournalEntry> entries;
    if (!ReadReindexPromotionJournal(journal_path, &entries, error)) {
        return false;
    }

    std::error_code ec;
    bool any_temp_entries = false;
    for (const auto& entry : entries) {
        if (std::filesystem::exists(entry.temp_path, ec) && !ec) {
            any_temp_entries = true;
            break;
        }
        ec.clear();
    }

    for (const auto& entry : entries) {
        const bool live_exists = std::filesystem::exists(entry.live_path, ec);
        if (ec) {
            if (error) {
                *error = "stat-live-path-" + entry.label + ": " + ec.message();
            }
            return false;
        }
        const bool temp_exists = std::filesystem::exists(entry.temp_path, ec);
        if (ec) {
            if (error) {
                *error = "stat-temp-path-" + entry.label + ": " + ec.message();
            }
            return false;
        }
        const bool backup_exists = std::filesystem::exists(entry.backup_path, ec);
        if (ec) {
            if (error) {
                *error = "stat-backup-path-" + entry.label + ": " + ec.message();
            }
            return false;
        }

        if (temp_exists) {
            if (live_exists && !backup_exists) {
                std::filesystem::rename(entry.live_path, entry.backup_path, ec);
                if (ec) {
                    if (error) {
                        *error = "backup-live-during-recovery-" + entry.label + ": " + ec.message();
                    }
                    return false;
                }
                if (entry.sqlite_sidecars &&
                    !RenameSqliteSidecarsIfPresent(entry.live_path, entry.backup_path, ec)) {
                    if (error) {
                        *error = "backup-sqlite-sidecars-during-recovery-" + entry.label + ": " + ec.message();
                    }
                    return false;
                }
            }

            std::filesystem::rename(entry.temp_path, entry.live_path, ec);
            if (ec) {
                if (error) {
                    *error = "promote-temp-during-recovery-" + entry.label + ": " + ec.message();
                }
                return false;
            }
            if (entry.sqlite_sidecars &&
                !RenameSqliteSidecarsIfPresent(entry.temp_path, entry.live_path, ec)) {
                if (error) {
                    *error = "promote-sqlite-sidecars-during-recovery-" + entry.label + ": " + ec.message();
                }
                return false;
            }
        } else if (!live_exists && backup_exists) {
            std::filesystem::rename(entry.backup_path, entry.live_path, ec);
            if (ec) {
                if (error) {
                    *error = "restore-backup-during-recovery-" + entry.label + ": " + ec.message();
                }
                return false;
            }
            if (entry.sqlite_sidecars &&
                !RenameSqliteSidecarsIfPresent(entry.backup_path, entry.live_path, ec)) {
                if (error) {
                    *error = "restore-sqlite-sidecars-during-recovery-" + entry.label + ": " + ec.message();
                }
                return false;
            }
        } else if (!live_exists && !backup_exists) {
            if (error) {
                *error = "missing-live-and-backup-during-recovery-" + entry.label;
            }
            return false;
        } else if (any_temp_entries && live_exists && backup_exists) {
            // Another artifact still had a temp rebuild pending, so preserve
            // the fully promoted live artifact and keep its pre-reindex backup.
        }

        RemoveSqliteSidecars(entry.temp_path, ec);
        std::filesystem::remove_all(entry.temp_path, ec);
        ec.clear();
    }

    std::filesystem::remove(journal_path, ec);
    if (ec) {
        if (error) {
            *error = "remove-journal: " + ec.message();
        }
        return false;
    }

    return true;
}

bool QuarantineHeaderStoreDirectory(const std::filesystem::path& headers_path,
                                    const std::filesystem::path& backup_path,
                                    std::string& detail) {
    std::error_code ec;
    if (!std::filesystem::exists(headers_path, ec) || ec) {
        detail = "source header store directory is missing";
        return true;
    }

    std::filesystem::rename(headers_path, backup_path, ec);
    if (!ec) {
        detail = "renamed in place";
        return true;
    }

    const std::string rename_error = ec.message();
    ec.clear();
    std::filesystem::copy(headers_path,
                          backup_path,
                          std::filesystem::copy_options::recursive,
                          ec);
    if (ec) {
        detail = "rename failed (" + rename_error + "); copy failed (" + ec.message() + ")";
        return false;
    }

    ec.clear();
    std::filesystem::remove_all(headers_path, ec);
    if (ec) {
        detail = "copied to backup but failed to remove source (" + ec.message() + ")";
        return false;
    }

    detail = "copied recursively after rename failed (" + rename_error + ")";
    return true;
}

// Helper: Deserialize block from P2P message
Block DeserializeBlockFromP2PMessage(const ::P2PMessage& msg) {
    auto block_opt = Block::Deserialize(
        reinterpret_cast<const uint8_t*>(msg.payload.data()),
        msg.payload.size());
    if (!block_opt.has_value()) {
        throw std::runtime_error("Block::Deserialize failed");
    }
    return *block_opt;
}

MempoolTransaction DeserializeTransactionFromP2PMessage(const ::P2PMessage& msg) {
    return DecodeRelayTransaction(msg.payload, RelayTransactionReadMode::AvailableFamilies);
}

// Peer ID mapping (simple hash-based for now)
// TODO: Replace with proper bidirectional mapping maintained by P2PService
std::unordered_map<std::string, uint64_t> g_peer_addr_to_id;
std::unordered_map<uint64_t, std::string> g_peer_id_to_addr;
std::mutex g_peer_id_mutex;

uint64_t GetPeerID(const std::string& peer_addr) {
    std::lock_guard<std::mutex> lock(g_peer_id_mutex);
    auto it = g_peer_addr_to_id.find(peer_addr);
    if (it != g_peer_addr_to_id.end()) {
        return it->second;
    }
    // Create new ID
    uint64_t peer_id = daemon::HeaderPeerId(peer_addr);
    g_peer_addr_to_id[peer_addr] = peer_id;
    g_peer_id_to_addr[peer_id] = peer_addr;
    return peer_id;
}

std::string GetPeerAddress(uint64_t peer_id) {
    std::lock_guard<std::mutex> lock(g_peer_id_mutex);
    auto it = g_peer_id_to_addr.find(peer_id);
    return (it != g_peer_id_to_addr.end()) ? it->second : "";
}

} // anonymous namespace

// Constructor implementation (must be in .cpp to allow unique_ptr with forward-declared types)
DaemonApp::DaemonApp() = default;

void DaemonApp::SetLockedDatadir(const daemon::DatadirGuard& guard) {
    if (!guard.IsHeld()) throw std::logic_error("DaemonApp requires a held datadir guard");
    locked_datadir_ = guard.DataDir();
    locked_datadir_guard_ = &guard;
}

// Destructor implementation (must be in .cpp to allow unique_ptr with forward-declared types)
void DaemonApp::ClosePoolRuntime() noexcept {
    const auto owner=pool_manager_runtime_;
    if (!owner) return;
    try {owner->ClosePayments();owner->stopMaintenanceThread();}
    catch (...) {std::terminate();}
    pool_manager_runtime_.reset();
}

DaemonApp::~DaemonApp() {
    try {
        Stop();
    } catch (...) {
        std::cerr << "[DaemonApp] Exception in destructor during Stop()" << std::endl;
    }
    // Stop first detaches typed notifications, then joins workers. This fallback
    // also covers initialized-but-never-started and failed-start lifetimes.
    ClosePoolRuntime();
    // Explicitly reset members that might throw during destruction.
    try { chain_db_.reset(); } catch (...) {
        std::cerr << "[DaemonApp] Exception destroying ChainDB" << std::endl;
    }
    try { socket_wallet_server_.reset(); } catch (...) {}
    #ifndef DISABLE_GRPC
    try { grpc_server_.reset(); } catch (...) {}
    #endif
}

DaemonApp::RecoveryStorage DaemonApp::PrepareRecoveryFolderStorage(
        const std::filesystem::path& datadir, std::string& detail) {
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
    if (Params().orchard_activation_height == UINT32_MAX) { detail = "Orchard is not scheduled on this network"; return RecoveryStorage::NotNeeded; }
    try {
        const auto report = daemon::EnsureSeparatedShieldedLayout(datadir, datadir / "blockchain" / "chaindb");
        detail = report.detail;
        return report.outcome == daemon::StorageUpgradeOutcome::Upgraded ? RecoveryStorage::Upgraded
             : report.outcome == daemon::StorageUpgradeOutcome::Refused ? RecoveryStorage::Refused
                                                                        : RecoveryStorage::NotNeeded;
    } catch (const std::exception& error) {
        detail = error.what();
        return RecoveryStorage::Refused;
    }
#else
    // Without the private-payments backend there is no first-start store
    // set-up and no way to follow the chain past activation, so a recovery
    // folder cannot be served by this build at all.
    (void)datadir; detail = "this build has no private payments support";
    return RecoveryStorage::Refused;
#endif
}

// The set-up pass of a brand-new folder writes the genesis records that nothing
// writes later. It is over in a moment and is not left half done.
bool DaemonApp::StopRequestedWhileStarting() const {
    return !fresh_store_bootstrap_only_ && startup::StopRequested();
}

bool DaemonApp::Init(int argc, char** argv) {
    startup::Progress("opening");
    std::cout << "[DaemonApp] Initializing services..." << std::endl;

    ClosePoolRuntime();
    // Defensive reset for repeated Init() on the same DaemonApp instance.
    // Drop any retained service pointers/DB handles from prior attempts.
    auto request_shutdown = std::move(ctx_.request_shutdown);
    auto reopen_rpc_gate = std::move(ctx_.reopen_rpc_gate);
    ctx_ = DaemonContext{};
    ctx_.request_shutdown = std::move(request_shutdown);
    ctx_.reopen_rpc_gate = std::move(reopen_rpc_gate);
    services_.clear();
    chain_db_.reset();

    bool init_succeeded = false;
    struct InitFailureGuard {
        DaemonApp* self;
        bool* success;
        ~InitFailureGuard() {
            if (!self || !success || *success) {
                return;
            }
            // Init() failed before Start(); aggressively clear partial state so a
            // subsequent in-process retry does not inherit stale singletons/handles.
            self->ClosePoolRuntime();
            auto request_shutdown = std::move(self->ctx_.request_shutdown);
            auto reopen_rpc_gate = std::move(self->ctx_.reopen_rpc_gate);
            DaemonContext::setInstance(nullptr);
            self->ctx_ = DaemonContext{};
            self->ctx_.request_shutdown = std::move(request_shutdown);
            self->ctx_.reopen_rpc_gate = std::move(reopen_rpc_gate);
            self->services_.clear();
            self->chain_db_.reset();
            self->wallet_logger_.reset();
            self->p2p_logger_.reset();
            self->mining_logger_.reset();
            self->mempool_logger_.reset();
            self->logger_router_.reset();
        }
    } init_failure_guard{this, &init_succeeded};

    // ═══════════════════════════════════════════════════════════════════════════
    // CRITICAL: Verify BlockHeader serialization round-trip at startup
    // This catches field order mismatches that break P2P relay (timestamp corruption)
    // ═══════════════════════════════════════════════════════════════════════════
    if (!VerifyBlockHeaderSerializationRoundTrip()) {
        std::cerr << "FATAL: BlockHeader serialization round-trip failed!" << std::endl;
        std::cerr << "This indicates a field order mismatch between Serialize/Deserialize." << std::endl;
        std::cerr << "Check include/common/serialization.h matches block.cpp SerializeForHash()." << std::endl;
        return false;
    }
    std::cout << "[DaemonApp] ✅ BlockHeader serialization round-trip verified" << std::endl;

    // Register DaemonContext as global singleton (for legacy global shim)
    DaemonContext::setInstance(&ctx_);
    std::cout << "[DaemonApp] Registered DaemonContext singleton" << std::endl;

    // Phase 1: Core infrastructure (no dependencies)
    std::cout << "[DaemonApp] Phase 1: Core infrastructure" << std::endl;

    // Logger first (no dependencies). Phase D.1 (Dinero Core 1.0):
    // file-logging is opt-in. Pass empty path here; the actual path
    // (if any) is populated below from `debug.log_file` after the
    // config-file loader runs.
    auto logger = std::make_shared<LoggerService>("");
    ctx_.logger = logger;
    services_.push_back(logger);

    // Config second (depends on logger)
    auto config = std::make_shared<ConfigService>();
    ctx_.config = config;
    services_.push_back(config);

    // Phase B (Dinero Core 1.0) — load config file BEFORE CLI flag parse so
    // that CLI flags can override file values (precedence: CLI > file >
    // defaults). Two-step:
    //   1. Pre-scan argv for --conf and --datadir to determine the config
    //      path. We don't Set() these here; the full CLI parse below will.
    //   2. LoadConfigFile() applies the file's keys via ConfigService::Set(),
    //      which handles flat→dotted normalization and multi-value-key
    //      append semantics.
    // After step 2, the existing CLI parse loop runs unchanged. Single-value
    // CLI flags overwrite file values; multi-value flags append (matching
    // Bitcoin Core's bitcoin.conf behavior).
    if (argc > 0 && argv != nullptr) {
        std::string cli_conf_path;
        std::string cli_datadir;
        for (int i = 1; i < argc; i++) {
            std::string arg = argv[i];
            // -conf=<path> or --conf=<path>
            if (arg.rfind("--conf=", 0) == 0) {
                cli_conf_path = arg.substr(7);
            } else if (arg.rfind("-conf=", 0) == 0) {
                cli_conf_path = arg.substr(6);
            } else if ((arg == "--conf" || arg == "-conf") && i + 1 < argc) {
                cli_conf_path = argv[i + 1];
            }
            // -datadir=<path> or --datadir=<path>
            else if (arg.rfind("--datadir=", 0) == 0) {
                cli_datadir = arg.substr(10);
            } else if (arg.rfind("-datadir=", 0) == 0) {
                cli_datadir = arg.substr(9);
            } else if ((arg == "--datadir" || arg == "-datadir") && i + 1 < argc) {
                cli_datadir = argv[i + 1];
            }
        }

        // If --datadir was given, seed wallet.datadir before computing the
        // default config path. Set() will be called again during the full
        // CLI parse below — single-value keys are last-wins, so this is safe.
        if (locked_datadir_) {
            config->Set("datadir", locked_datadir_->string());
        } else if (!cli_datadir.empty()) {
            config->Set("datadir", cli_datadir);
        }

        std::string conf_path = cli_conf_path.empty()
            ? config->DefaultConfigPath()
            : cli_conf_path;

        if (!config->LoadConfigFile(conf_path)) {
            std::cerr << "[DaemonApp] WARNING: I/O error reading config file "
                      << conf_path << "; proceeding with CLI flags + defaults"
                      << std::endl;
        }
    }

    // Parse command-line arguments and inject into ConfigService
    if (argc > 0 && argv != nullptr) {
        for (int i = 1; i < argc; i++) {
            std::string arg = argv[i];

            // NOTE: --no-stratum flag deprecated - stratum is now separate binary
            // Use dinero-stratum binary instead
            if (arg == "--no-stratum" || arg == "--stratum") {
                std::cout << "[DaemonApp] Note: Stratum flags deprecated. Use separate dinero-stratum binary." << std::endl;
                continue;
            }

            // Pure boolean flags — never take a value, even space-separated
            if (arg == "-daemon" || arg == "--help" || arg == "-h" ||
                arg == "--version" || arg == "-v" || arg == "--testnet" ||
                arg == "--regtest" || arg == "--reindex" || arg == "--reindex-chainstate" ||
                arg == "--confirm" || arg == "--repair-db") {
                continue;
            }

            // Parse -key=value or --key=value format
            if ((arg.substr(0, 2) == "--" || arg.substr(0, 1) == "-") &&
                arg.find('=') != std::string::npos) {
                size_t eq_pos = arg.find('=');
                size_t key_start = (arg[1] == '-') ? 2 : 1;  // Skip - or --
                std::string key = arg.substr(key_start, eq_pos - key_start);
                std::string value = arg.substr(eq_pos + 1);

                // Append comma-separated for multi-value keys (e.g. multiple -addnode flags)
                if (key == "addnode" || key == "connect") {
                    std::string existing = config->GetString(key, "");
                    if (!existing.empty()) {
                        config->Set(key, existing + "," + value);
                    } else {
                        config->Set(key, value);
                    }
                } else {
                    config->Set(key, value);
                }
            }
            // Parse --key value format (space-separated)
            // Optional-value flags: --listen, --rpc, --server
            //   - --listen 0  -> listen=0
            //   - --listen    -> listen=1
            // Value-required flags: all others (e.g. --datadir /path)
            else if (arg.substr(0, 1) == "-") {
                size_t key_start = (arg.size() > 1 && arg[1] == '-') ? 2 : 1;
                std::string key = arg.substr(key_start);
                const bool optional_bool_flag =
                    (arg == "--rpc" || arg == "--listen" || arg == "--server" ||
                     arg == "-rpc" || arg == "-listen" || arg == "-server" ||
                     arg == "--rpc-readonly" || arg == "-rpc-readonly");

                if (i + 1 < argc) {
                    std::string next = argv[i + 1];
                    if (!next.empty() && next[0] != '-') {
                        // Append comma-separated for multi-value keys
                        if (key == "addnode" || key == "connect") {
                            std::string existing = config->GetString(key, "");
                            if (!existing.empty()) {
                                config->Set(key, existing + "," + next);
                            } else {
                                config->Set(key, next);
                            }
                        } else {
                            config->Set(key, next);
                        }
                        i++;  // Skip the value arg
                    } else if (optional_bool_flag) {
                        // Next arg is another flag — optional bool present without explicit value
                        config->Set(key, "1");
                    }
                } else if (optional_bool_flag) {
                    // Last arg — optional bool present without explicit value
                    config->Set(key, "1");
                }
            }
        }
    }

    // The native executable already owns this resolved root. Keep every
    // service and upgrade/recovery path on that same root, even if the CLI
    // spelling is a symlink or a config file supplies a different datadir.
    // Embedded callers without a datadir guard retain their existing API.
    if (locked_datadir_) config->Set("datadir", locked_datadir_->string());

    // A node that was killed could not remove its work folders. This process
    // holds the folder's lock and has not made one of its own yet.
    if (static std::atomic<bool> looked{false};
        locked_datadir_guard_ && locked_datadir_guard_->IsHeld() && !looked.exchange(true)) {
        const std::filesystem::path root = locked_datadir_guard_->DataDir();
        const auto removed = wallet::detail::RuntimeReplaySpool::RemoveLeftovers(root) +
            wallet::detail::RuntimeReplaySpool::RemoveLeftovers(root / "blockchain");
        if (removed) std::cout << "[DaemonApp] Removed " << removed << " work folder(s) of a node that was killed" << std::endl;
    }

    // Phase D.1 (Dinero Core 1.0): wire `debug.log_file` from final
    // config (file + CLI overrides applied) into LoggerService BEFORE
    // app.Start() runs the LoggerService::Start() lifecycle hook. Empty
    // string ⇒ no file logging, log to stderr/journal only (the new 1.0
    // default). Operators wanting file logging set `debug.log_file =
    // <path>` in dinero.conf or pass `--debug.log_file=<path>`.
    logger->SetLogPath(config->GetString("debug.log_file", ""));
    // issue #224: bound the on-disk log so an unattended node can't fill the
    // disk when file logging is enabled. Defaults: 50 MB per file, keep 5
    // archives (~300 MB max). `debug.log_max_size_mb = 0` disables rotation.
    {
        const int max_mb = config->GetInt("debug.log_max_size_mb", 50);
        const int max_files = config->GetInt("debug.log_max_files", 5);
        const std::size_t max_bytes =
            max_mb <= 0 ? 0 : static_cast<std::size_t>(max_mb) * 1024U * 1024U;
        logger->SetRotation(max_bytes,
                            max_files < 1 ? 1U : static_cast<std::uint32_t>(max_files));
    }

    auto ApplySyncProfilePolicy = [&]() {
        // Resolve sync profile. sync-profile is authoritative.
        // Without sync-profile, keep legacy utreexo-stateless compatibility.
        std::string sync_profile = config->GetString("sync-profile", "");
        std::transform(sync_profile.begin(), sync_profile.end(), sync_profile.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        const bool legacy_stateless = config->GetBool("utreexo-stateless", false);
        if (sync_profile.empty()) {
            sync_profile = legacy_stateless ? "ios_utreexo" : "mac_fullblock";
        }

        if (sync_profile == "ios_utreexo") {
            GetConfig().utreexo_stateless = true;
            GetConfig().allow_local_mining = false;
            GetConfig().allow_pool_mining = false;

            // Mobile defaults: compact sync footprint.
            if (config->GetInt("maxconnections", 0) <= 0) {
                config->Set("maxconnections", "4");
            }
            if (config->GetInt("dbcache", 0) <= 0) {
                config->Set("dbcache", "128");
            }

            // Hard-disable local mining in stateless/iOS profile.
            config->Set("gen", "0");
            config->Set("genproclimit", "0");
        } else if (sync_profile == "mac_fullblock") {
            GetConfig().utreexo_stateless = false;
            GetConfig().allow_local_mining = true;
            GetConfig().allow_pool_mining = true;

            // Desktop defaults: full sync resources.
            if (config->GetInt("maxconnections", 0) <= 0) {
                config->Set("maxconnections", "125");
            }
            if (config->GetInt("dbcache", 0) <= 0) {
                config->Set("dbcache", "450");
            }
        } else {
            std::cout << "[DaemonApp] WARNING: Unknown sync profile '" << sync_profile
                      << "', falling back to legacy utreexo-stateless="
                      << (legacy_stateless ? "1" : "0") << std::endl;
            GetConfig().utreexo_stateless = legacy_stateless;
            GetConfig().allow_local_mining = true;
            GetConfig().allow_pool_mining = true;
            sync_profile = GetConfig().utreexo_stateless ? "ios_utreexo" : "mac_fullblock";
        }

        GetConfig().sync_profile = sync_profile;

        // AssumeUTXO forward-connect: default ON for the mobile (ios_utreexo)
        // profile — a phone should be usable at the live tip in minutes, not
        // held at the snapshot base for the full historical re-validation.
        // Explicit config wins; both key spellings accepted (config keys are
        // stored verbatim — the assumeutxo_snapshot hyphen/underscore lesson).
        {
            const bool profile_default = (sync_profile == "ios_utreexo");
            GetConfig().assumeutxo_forward_connect = config->GetBool(
                "assumeutxo_forward_connect",
                config->GetBool("assumeutxo-forward-connect", profile_default));
            if (GetConfig().assumeutxo_forward_connect) {
                std::cout << "[DaemonApp] AssumeUTXO forward-connect ENABLED"
                          << " (profile=" << sync_profile << ")" << std::endl;
            }
        }

        GetConfig().utreexo_bridge = config->GetBool("utreexo-bridge", true);

        // Forest checkpoint delta campaign
        // (docs/design/forest-checkpoint-deltas.md). Full forest checkpoint
        // every N blocks (default 500); per-block delta sidecars + replay
        // restore cover everything in between. utreexo.checkpoint_interval=1
        // restores the pre-campaign per-block checkpoint behavior.
        {
            const int interval_raw =
                config->GetInt("utreexo.checkpoint_interval", 500);
            GetConfig().utreexo_checkpoint_interval =
                interval_raw > 1 ? static_cast<uint32_t>(interval_raw) : 1;
            std::cout << "[DaemonApp] utreexo.checkpoint_interval="
                      << GetConfig().utreexo_checkpoint_interval
                      << (GetConfig().utreexo_checkpoint_interval == 1
                              ? " (full checkpoint every block)"
                              : " (delta sidecars between full checkpoints)")
                      << std::endl;
        }

        // Phase 3a of the shielded reorg invertibility plan
        // (docs/specs/atomic_consensus_persistence_phase3.md). Hidden
        // flag, default off. ConsensusWriteBatch::IsEnabled() reads
        // this. Phase 3a scaffold only — DEV / REGTEST USE ONLY.
        // Do NOT enable on the live fleet until phase 3b lands the
        // working-copy pattern + journal row + DisconnectTip
        // routing. With the flag on today, only ConnectTip's UTXO
        // mutations route through the batch; DisconnectTip and the
        // remaining containers stay on legacy persist paths.
        GetConfig().consensus_atomic_persist =
            config->GetBool("consensus.atomic_persist", false);
        if (GetConfig().consensus_atomic_persist) {
            std::cout << "[DaemonApp] consensus.atomic_persist=1 "
                      << "(PHASE 3A SCAFFOLD — DEV/REGTEST ONLY) — "
                      << "ConnectTip's UTXO map mutations route through "
                      << "ConsensusWriteBatch. DisconnectTip and other "
                      << "containers stay on legacy persist paths in 3a."
                      << std::endl;
        }

        const std::string request_type = GetConfig().utreexo_stateless ? "MSG_UTREEXO_BLOCK" : "MSG_BLOCK";
        const int configured_max_peers = config->GetInt("maxconnections", GetConfig().utreexo_stateless ? 4 : 125);
        std::cout << "[DaemonApp] Sync profile: " << GetConfig().sync_profile
                  << " | mode=" << (GetConfig().utreexo_stateless ? "STATELESS" : "STATEFUL")
                  << " | getdata=" << request_type
                  << " | maxconnections=" << configured_max_peers
                  << " | mining_local=" << (GetConfig().allow_local_mining ? "1" : "0")
                  << " | mining_pool=" << (GetConfig().allow_pool_mining ? "1" : "0")
                  << std::endl;

        if (GetConfig().utreexo_bridge) {
            std::cout << "[DaemonApp] Utreexo bridge mode ENABLED" << std::endl;
        }
    };

    ApplySyncProfilePolicy();

    // NOTE: this list of snapshot settings is repeated in the wallet index v3
    // start-up check further down ("refuses configured snapshot bootstrap").
    // A new snapshot setting must be added to BOTH lists.
    // A wallet recovery folder rebuilds history from the first block. A
    // snapshot from ANY source (command line or configuration file) must
    // be refused before the fresh-store bootstrap can load it: once
    // loaded, the folder is the kind being recovered from, for good.
    {
        const std::string recovery_datadir = config->GetString("datadir", "");
        if (!recovery_datadir.empty() &&
            !daemon::RecoveryTargetState(recovery_datadir).empty() &&
            (!config->GetString("assumeutxo_snapshot", "").empty() ||
             !config->GetString("assumeutxo-snapshot", "").empty() ||
             !config->GetString("assumeutxo_snapshot_fallbacks", "").empty() ||
             !config->GetString("assumeutxo-snapshot-fallbacks", "").empty() ||
             GetConfig().assumeutxo_forward_connect)) {
            std::cerr << "[FATAL] This data folder is rebuilding wallet history from the first block; "
                         "it cannot start from a snapshot (snapshot settings found in its configuration).\n";
            return false;
        }
    }

    auto ConfigurePoolAccountingRuntime = [&]() {
        const bool pool_requested = config->GetBool("pool.accounting.enable", false);

        bool pool_enabled = false;
        std::string disable_reason;
        std::shared_ptr<pool::PoolDB> pool_db;
        std::shared_ptr<pool::PoolManager> pool_manager;

        if (!pool_requested) {
            disable_reason =
                "Pool accounting disabled by default (set --pool.accounting.enable=1 to activate)";
        } else if (!GetConfig().allow_pool_mining) {
            disable_reason = "Pool accounting disabled by sync profile: " + GetConfig().sync_profile;
        } else {
            const std::filesystem::path pool_dir =
                std::filesystem::path(config->DataDir()) / "pool";
            const std::filesystem::path pool_db_path = pool_dir / "pool_accounting.sqlite";

            try {
                std::filesystem::create_directories(pool_dir);
                auto candidate = std::make_shared<pool::PoolDB>(pool_db_path.string());
                if (!candidate->initialize()) {
                    disable_reason = "Failed to initialize pool accounting DB: " + pool_db_path.string();
                } else {
                    auto manager_candidate = std::make_shared<pool::PoolManager>(pool_db_path.string());
                    if (!manager_candidate->initialize()) {
                        disable_reason = "Failed to initialize pool manager: " + pool_db_path.string();
                    } else {
                        pool_db = std::move(candidate);
                        pool_manager = std::move(manager_candidate);
                        pool_enabled = true;
                    }
                }
            } catch (const std::exception& e) {
                disable_reason = std::string("Pool accounting startup failed: ") + e.what();
            }
        }

        pool_manager_runtime_ = pool_manager;
        din::rpc::configurePoolRpc(pool_db, pool_manager, pool_enabled, disable_reason);
        if (pool_enabled) {
            std::cout << "[DaemonApp] Pool accounting: ENABLED" << std::endl;
        } else {
            std::cout << "[DaemonApp] Pool accounting: DISABLED (" << disable_reason << ")" << std::endl;
        }
    };

    // Phase 2: Data layer (depends on logger + config)
    auto chainstate = std::make_shared<ChainstateService>();
    std::cout << "[DaemonApp] Phase 2: Data layer" << std::endl;

    // ═══════════════════════════════════════════════════════════════════════════
    // ONE DB Definition: DaemonApp constructs ChainDB and ChainManager
    // ═══════════════════════════════════════════════════════════════════════════
    std::filesystem::path data_dir_path;
    std::filesystem::path chain_db_path;
    // Routing only: no state is enrolled until ChainstateService authenticates
    // the retained snapshot proof, selected ancestry and current catalog.
    bool compact_snapshot_reopen = false;
    bool compact_activation_reopen = false;
    bool full_archive_v3_preflight = false;
    std::unique_ptr<BlockStorage> startup_block_storage;

    try {
        chain_db_ = std::make_shared<ChainDB>();

        // Get datadir (use same default as ConfigService: ~/.dinero)
        // Note: config isn't initialized yet, so we get the raw value or default
        std::string datadir_str = ctx_.config->GetString("datadir", "~/.dinero");

        // Expand tilde if present
        if (datadir_str.size() > 0 && datadir_str[0] == '~') {
            const char* home = std::getenv("HOME");
            if (home) {
                if (datadir_str.size() == 1) {
                    datadir_str = home;
                } else if (datadir_str[1] == '/') {
                    datadir_str = std::string(home) + datadir_str.substr(1);
                }
            }
        }

        data_dir_path = datadir_str;
        chain_db_path = data_dir_path / "blockchain" / "chaindb";

        // Detect v3 before handoff/reindex recovery, storage upgrade, or a
        // read-write ChainDB open. A v3 index is metadata-only and must never
        // enter a legacy repair or compact startup route. The explicit offline
        // upgrade remains the only way to convert an ordinary v2 installation.
        const auto startup_index_path = chain_db_path.parent_path() / "utxo";
        const auto startup_index_version = ReadWalletIndexSchemaVersionReadOnly(startup_index_path);
        // See the same test in main.cpp: a recovery folder whose own
        // conversion was cut short is still v2 with a rollback copy, and the
        // start that follows resumes that conversion.
        const bool resumable_recovery_conversion = startup_index_version && *startup_index_version == 2 &&
            daemon::RecoveryTargetState(data_dir_path) == "complete";
        if ((!startup_index_version || *startup_index_version != 3) &&
            WalletIndexHasFullArchiveV3FootprintReadOnly(startup_index_path, !resumable_recovery_conversion))
            throw std::runtime_error("Wallet index v3 footprint remains; refusing legacy startup");
        // dinerod checks a wallet recovery folder before it gets here. These
        // are the same two rules for every other way in: a host that embeds
        // the node, or a start with no data folder named (the current
        // directory). An unfinished copy must not be run, and a finished one
        // only on the v3 index, which is what rebuilds a copied wallet's
        // history; on v2 it would sync for days and then refuse every wallet.
        {
            const auto recovery = daemon::RecoveryTargetState(data_dir_path);
            if (recovery == "unfinished")
                throw std::runtime_error("This data folder holds an unfinished wallet copy; "
                                         "finish the copy before starting a node in it");
            if (recovery == "complete" && !fresh_store_bootstrap_only_ &&
                (!startup_index_version || *startup_index_version != 3))
                throw std::runtime_error("This wallet recovery folder has not been prepared to rebuild wallet "
                                         "history; start it with dinerod, which prepares it first");
        }
        if (fresh_store_bootstrap_only_ && startup_index_version && *startup_index_version == 3) {
            // The preliminary pass only creates a genuinely new store. An
            // existing v3 source belongs to the real locked pass below;
            // return before this pass can run handoff or reindex recovery.
            fresh_store_created_ = false;
            return true;
        }
        if (startup_index_version && *startup_index_version == 3) {
            if (!locked_datadir_guard_ || !locked_datadir_guard_->IsHeld())
                throw std::runtime_error("Wallet index v3 startup requires a locked datadir");
            if (GetConfig().sync_profile != "mac_fullblock" ||
                GetConfig().utreexo_stateless ||
                ctx_.config->GetBool("utreexo-stateless", false) ||
                !ctx_.config->GetBool("storage.archival", true) ||
                !ctx_.config->GetString("storage.prune_target", "").empty())
                throw std::runtime_error("Wallet index v3 startup requires full archival profile without pruning");
            if (!ctx_.config->GetString("assumeutxo_snapshot", "").empty() ||
                !ctx_.config->GetString("assumeutxo-snapshot", "").empty() ||
                !ctx_.config->GetString("assumeutxo_snapshot_fallbacks", "").empty() ||
                !ctx_.config->GetString("assumeutxo-snapshot-fallbacks", "").empty() ||
                GetConfig().assumeutxo_forward_connect)
                // (Same list as the wallet recovery folder check above; keep both in step.)
                throw std::runtime_error("Wallet index v3 startup refuses configured snapshot bootstrap");
            for (int i = 1; argv && i < argc; ++i) {
                const std::string arg = argv[i];
                if (arg.starts_with("--reindex") || arg.starts_with("--repair-") ||
                    arg.starts_with("--recover-") || arg.starts_with("--rebuild-"))
                    throw std::runtime_error("Wallet index v3 startup refuses legacy maintenance options");
            }
            RequireFullArchiveWalletV3StartupSource(data_dir_path, chain_db_path,
                                                   startup_index_path);
            full_archive_v3_preflight = true;
        }

        // Never create/repair/open over a selected or interrupted activation
        // swap. This is routing refusal, not an owner factory. The dedicated
        // authenticated startup path must consume the exact held-root intent.
        if(!storage::OrchardHandoffControlsAbsent(data_dir_path/"blockchain")) {
            if(fresh_store_bootstrap_only_){fresh_store_created_=false;return true;}
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
            if(!GetConfig().utreexo_stateless||!locked_datadir_guard_)
                throw std::runtime_error("Completed activation startup requires the real locked stateless root");
            chain_db_=chainstate->StageCompletedActivationRoot(*locked_datadir_guard_);
            compact_activation_reopen=true;compact_snapshot_reopen=true;
#else
            throw std::runtime_error("Authenticated activation handoff requires the Orchard runtime for dedicated closed-store recovery");
#endif
        }

        std::filesystem::create_directories(chain_db_path.parent_path());

        const auto reindex_promotion_journal = ReindexPromotionJournalPath(data_dir_path);
        const bool had_interrupted_reindex_promotion =
            std::filesystem::exists(reindex_promotion_journal);
        if (had_interrupted_reindex_promotion && GetConfig().utreexo_stateless) {
            std::cerr << "[DaemonApp] Compact startup refuses interrupted legacy reindex promotion" << std::endl;
            return false;
        }
        std::string reindex_recovery_error;
        if (!RecoverInterruptedReindexPromotion(data_dir_path, &reindex_recovery_error)) {
            std::cerr << "[DaemonApp] ❌ Failed to recover interrupted reindex promotion: "
                      << reindex_recovery_error << std::endl;
            return false;
        }
        if (had_interrupted_reindex_promotion) {
            std::cout << "[DaemonApp] ✅ Recovered interrupted reindex promotion before ChainDB init" << std::endl;
        }

        // ═══════════════════════════════════════════════════════════════════════════
        // Phase E.2.b: Disk Space Check
        // ═══════════════════════════════════════════════════════════════════════════
        // CRITICAL: Check disk space before initializing ChainDB
        // This prevents starting with insufficient disk space
        {
            std::cout << "\n";
            std::cout << "════════════════════════════════════════════════════════════════\n";
            std::cout << "💾 DISK SPACE CHECK (Phase E.2.b)\n";
            std::cout << "════════════════════════════════════════════════════════════════\n";

            storage::DiskSpaceMonitor disk_monitor(data_dir_path);
            auto disk_info = disk_monitor.checkDiskSpace();

            // Show disk usage report
            std::cout << disk_monitor.getDiskUsageReport();

            // FATAL: Refuse to start if disk is full
            if (disk_info.status == storage::DiskSpaceStatus::FULL) {
                std::cerr << "\n❌ FATAL: Insufficient disk space to start node\n";
                std::cerr << "   Available: " << (disk_info.available_bytes / (1024.0 * 1024.0 * 1024.0)) << " GB\n";
                std::cerr << "   Minimum required: 1.0 GB\n";
                std::cerr << "\n   Free up disk space and try again.\n\n";
                return false;
            }

            // CRITICAL: Warn if disk space is low
            if (disk_info.status == storage::DiskSpaceStatus::CRITICAL) {
                std::cerr << "\n⚠️  WARNING: Disk space CRITICAL\n";
                std::cerr << "   Node may stop accepting blocks soon.\n";
                std::cerr << "   Consider freeing up disk space or enabling pruning.\n\n";
            } else if (disk_info.status == storage::DiskSpaceStatus::LOW) {
                std::cerr << "\n⚠️  WARNING: Disk space LOW\n";
                std::cerr << "   Monitor disk usage closely.\n\n";
            } else {
                std::cout << "\n✅ Disk space check passed. Continuing startup...\n\n";
            }
        }

        if (fresh_store_bootstrap_only_) {
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
            fresh_store_created_ = automatic_storage_upgrade_ &&
                Params().orchard_activation_height != UINT32_MAX &&
                (repeat_fresh_store_bootstrap_ || daemon::IsBrandNewStore(chain_db_path));
#else
            fresh_store_created_ = false;  // no upgrade without the Orchard backend
#endif
            if (!fresh_store_created_) {
                // Nothing to bootstrap: return before ChainDB is opened.
                std::cout << "[DaemonApp] No fresh-store bootstrap needed" << std::endl;
                return true;
            }
        }
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER  // the migration engine ships with the Orchard backend
        if(daemon::IsBrandNewStore(chain_db_path)) {
            // A configured v6 bootstrap may create a NEW separated store directly; the
            // payload still has to pass selected-chain authentication at load.
            const std::filesystem::path snapshot=ctx_.config->GetString("assumeutxo_snapshot","");
            std::error_code error;const auto type=std::filesystem::symlink_status(snapshot,error);
            if(!snapshot.empty()&&!error&&std::filesystem::is_regular_file(type)) {
                try {
                    std::ifstream input(snapshot,std::ios::binary);
                    const auto metadata=consensus::ReadOrchardSnapshotMetadata(input,68);
                    if(consensus::OrchardCatalogCommitmentActive(Params(),metadata.block_height)) {
                        if(fresh_store_bootstrap_only_) {
                            // main's preliminary run must not start P2P or
                            // attempt this load against a legacy store. The
                            // real Init below creates the empty READY layout;
                            // selected-header authentication still gates Load.
                            fresh_store_created_=false;
                            std::cout << "[DaemonApp] Configured v6 bootstrap: deferring fresh separated store to the real start" << std::endl;
                            return true;
                        }
                        if(GetConfig().utreexo_stateless&&!ctx_.config->CompactSnapshotBootstrapEnabled()) {
                            if(ctx_.logger)ctx_.logger->error("Compact v6 snapshot bootstrap disabled by local policy");
                            return false; // Refuse the requested load before creating storage.
                        }
                        OrchardSnapshotStore::CreateFreshStore(chain_db_path);
                    }
                } catch(const std::invalid_argument&) {
                    // Legacy/invalid files do not choose a storage layout.
                    // Their normal loader supplies the definitive error.
                }
            }
        }
        if (automatic_storage_upgrade_ && !fresh_store_bootstrap_only_ && !compact_activation_reopen &&
            !full_archive_v3_preflight &&
            Params().orchard_activation_height != UINT32_MAX) {
            // A refusal keeps the legacy store: the node runs until Orchard
            // activation and retries on every start (see the header).
            try {
                const auto upgrade = daemon::EnsureSeparatedShieldedLayout(
                    data_dir_path, chain_db_path, storage_upgrade_after_phase_, storage_upgrade_available_bytes_);
                if (upgrade.outcome == daemon::StorageUpgradeOutcome::Upgraded) {
                    ctx_.orchard_storage_upgrade_issue->store(daemon::StorageUpgradeIssue::None);
                    std::cout << "[DaemonApp] ✅ Shielded-state storage upgraded: " << upgrade.detail << std::endl;
                } else if (upgrade.outcome == daemon::StorageUpgradeOutcome::Refused) {
                    ctx_.orchard_storage_upgrade_issue->store(daemon::ClassifyStorageUpgradeIssue(upgrade.detail));
                    std::cerr << "[DaemonApp] ⚠️  Shielded-state storage upgrade refused (" << upgrade.detail
                              << "). This node cannot follow the chain past Orchard activation at height "
                              << Params().orchard_activation_height << " until it succeeds." << std::endl;
                } else ctx_.orchard_storage_upgrade_issue->store(daemon::StorageUpgradeIssue::None);
            } catch (const std::exception& e) {
                ctx_.orchard_storage_upgrade_issue->store(daemon::ClassifyStorageUpgradeIssue(e.what()));
                std::cerr << "[DaemonApp] ⚠️  Shielded-state storage upgrade failed: " << e.what()
                          << " (will retry on next start)" << std::endl;
            }
        }
#endif
        // A missing live name is safe only for a genuinely new store. Check
        // even when automatic upgrading, Orchard, or stateless operation is
        // disabled: ChainDB::init must not create an empty database over an
        // interrupted swap's rollback copy.
        if (!std::filesystem::exists(chain_db_path)) {
            for (const char* suffix : {".upgrade-candidate", ".upgrade-state",
                                       ".upgrade-state.tmp", ".legacy-v1", ".legacy-v1.retiring"}) {
                if (std::filesystem::exists(chain_db_path.string() + suffix)) {
                    std::cerr << "[DaemonApp] ❌ Incomplete shielded-state storage swap; refusing to create ChainDB"
                              << std::endl;
                    return false;
                }
            }
        }
        auto status = compact_activation_reopen?Status::Ok:chain_db_->init(chain_db_path);
        if (status != Status::Ok) {
            std::cerr << "[DaemonApp] ❌ Failed to initialize ChainDB: " << StatusToString(status) << std::endl;
            return false;
        }
        const auto snapshot_base = storage::ReadOrchardSnapshotBase(*chain_db_);
        const auto compact_binding = storage::ReadOrchardCompactStorageBinding(*chain_db_);
        if (snapshot_base && snapshot_base->profile == uint8_t(consensus::OrchardSnapshotProfile::Compact) && !compact_binding)
            throw std::runtime_error("Compact snapshot storage binding missing");
        if (compact_binding && GetConfig().utreexo_stateless) {
            const auto& base = snapshot_base;
            compact_snapshot_reopen = compact_activation_reopen || (base &&
                base->profile == uint8_t(consensus::OrchardSnapshotProfile::Compact) &&
                consensus::OrchardCatalogCommitmentActive(Params(), base->height));
        }
        if (compact_snapshot_reopen) {
            // A compact marker/base chooses ONLY the authentication route. It
            // cannot authorize full-state repair or generic startup backfills.
            for (int i = 1; argv && i < argc; ++i) {
                const std::string arg = argv[i];
                if (arg.starts_with("--reindex") || arg.starts_with("--repair-") ||
                    arg.starts_with("--recover-") || arg.starts_with("--rebuild-"))
                    throw std::runtime_error("Compact snapshot reopen refuses legacy maintenance options");
            }
            // Advisory recovery markers may survive a healthy forward sync.
            // Leave them intact; the skipped legacy orchestrator must never
            // replay a root-only store, even if automatic replay is re-armed.
            if(compact_activation_reopen)
                std::cout << "[DaemonApp] Completed activation reopen routed to full origin authentication; legacy backfills disabled" << std::endl;
            else std::cout << "[DaemonApp] Compact snapshot reopen routed to retained-proof authentication; legacy backfills disabled" << std::endl;
        } else {
            // Preserve the fail-closed full-storage guard for every legacy,
            // misconfigured, unknown or malformed compact store.
            storage::RequireFullOrchardStorage(*chain_db_);
        }
        // The full-archive v3 index is a separately authenticated wallet
        // source. Until the service graph routes its per-wallet receipts and
        // observations, never let either normal or v6-full startup pass it to
        // UTXOIndex::Initialize(), which is the legacy read-write initializer.
        // This probe runs under the main executable's DatadirGuard and makes
        // no index/schema changes. Compact v2 still takes its existing path.
        const auto wallet_index_path=chain_db_path.parent_path()/"utxo";
        const auto wallet_index_version=ReadWalletIndexSchemaVersionReadOnly(wallet_index_path);
        if(wallet_index_version && (*wallet_index_version<0 || *wallet_index_version>3))
            throw std::runtime_error("Wallet index schema version unsupported at startup");
        if(wallet_index_version && *wallet_index_version==3) {
            if (!full_archive_v3_preflight || compact_snapshot_reopen)
                throw std::runtime_error("Wallet index v3 startup route changed after source preflight");
            // The first read-only preflight already checked the expensive
            // backup and quarantined-row digests under this datadir lock.
            std::cout << "[DaemonApp] Wallet index v3 full-archive metadata-only route" << std::endl;
        }
        std::cout << "[DaemonApp] ✅ ChainDB constructed and initialized (ONE DB)" << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "[DaemonApp] ❌ Exception constructing ChainDB: " << e.what() << std::endl;
        return false;
    }

    // Pool accounting creates its directory and SQLite database. Defer it
    // until a v3 source has passed the read-only full-archive preflight, so a
    // rejected launch cannot publish pool state beside an invalid index.
    ConfigurePoolAccountingRuntime();
    if (pool_manager_runtime_)
        pool_manager_runtime_->setPaymentBackend(pool::MakeWalletPoolPaymentBackend(ctx_));

    // ChainDB is owned by DaemonApp; services use non-owning pointers.
    ChainDB* chain_db_ptr = chain_db_.get();

    if (!compact_snapshot_reopen) {
    // ─────────────────────────────────────────────────────────────────
    // Offline `--rebuild-undo-range=A:B` orchestrator (commit #5)
    // ─────────────────────────────────────────────────────────────────
    // Defaults to dry-run (preflight only); `--rebuild-undo-write` is
    // required to enable verified LIVE undo writes. Daemon exits
    // cleanly after the run — normal services are NEVER started.
    // The RocksDB exclusive lock on chain_db_ provides the "refuse if
    // another daemon is active on this datadir" guarantee: this lambda
    // runs inside the same exclusive-open window as `--reindex`.
    auto parse_height_range = [](const std::string& range,
                                 uint32_t& window_start,
                                 uint32_t& window_end,
                                 const char* flag_name) -> bool {
        const auto colon = range.find(':');
        if (colon == std::string::npos) {
            std::cerr << "[DaemonApp] ❌ " << flag_name << " expects A:B" << std::endl;
            return false;
        }
        try {
            window_start = static_cast<uint32_t>(std::stoul(range.substr(0, colon)));
            window_end = static_cast<uint32_t>(std::stoul(range.substr(colon + 1)));
        } catch (const std::exception&) {
            std::cerr << "[DaemonApp] ❌ " << flag_name << ": malformed numbers" << std::endl;
            return false;
        }
        return true;
    };

    auto run_header_metadata_recovery_if_requested = [&](bool& should_exit_after) -> bool {
        should_exit_after = false;
        std::optional<std::string> range_arg;
        bool write_flag = false;
        std::filesystem::path manifest_override;

        if (argc > 0 && argv != nullptr) {
            for (int i = 1; i < argc; i++) {
                const std::string arg = argv[i];
                const std::string range_prefix = "--recover-header-metadata-range=";
                const std::string manifest_prefix = "--recover-header-metadata-manifest=";
                if (arg.rfind(range_prefix, 0) == 0) {
                    range_arg = arg.substr(range_prefix.size());
                } else if (arg == "--recover-header-metadata-write") {
                    write_flag = true;
                } else if (arg.rfind(manifest_prefix, 0) == 0) {
                    manifest_override = arg.substr(manifest_prefix.size());
                }
            }
        }
        if (!range_arg.has_value()) {
            return true;
        }
        should_exit_after = true;

        uint32_t window_start = 0;
        uint32_t window_end = 0;
        if (!parse_height_range(*range_arg, window_start, window_end,
                                "--recover-header-metadata-range")) {
            return false;
        }

        std::cout << "\n";
        std::cout << "════════════════════════════════════════════════════════════════\n";
        std::cout << "🧭 OFFLINE HEADER-METADATA RECOVERY REQUESTED\n";
        std::cout << "════════════════════════════════════════════════════════════════\n";
        std::cout << "Window: [" << window_start << ", " << window_end << "]\n";
        std::cout << "Mode:   " << (write_flag ? "LIVE WRITES (--recover-header-metadata-write)"
                                               : "DRY RUN (default)") << "\n";
        if (!write_flag) {
            std::cout << "        Pass --recover-header-metadata-write to reconstruct missing rows.\n";
        }
        std::cout << "Manifest: " << (manifest_override.empty()
            ? (data_dir_path / "recover_header_metadata_manifest.json").string()
            : manifest_override.string()) << "\n";
        std::cout << "════════════════════════════════════════════════════════════════\n\n";

        auto recovery_block_storage = std::make_unique<BlockStorage>();
        const auto bs_status = recovery_block_storage->init(data_dir_path);
        if (bs_status != Status::Ok) {
            std::cerr << "[DaemonApp] ❌ Failed to init BlockStorage for header-metadata recovery: "
                      << StatusToString(bs_status) << std::endl;
            return false;
        }

        daemon::HeaderMetadataRecoveryOptions opts;
        ChainWriteToken recovery_write_token;
        opts.datadir = data_dir_path;
        opts.window_start = window_start;
        opts.window_end = window_end;
        opts.write = write_flag;
        opts.manifest_path_override = manifest_override.empty()
            ? (data_dir_path / "recover_header_metadata_manifest.json")
            : manifest_override;
        opts.live_chain_db = chain_db_ptr;
        opts.live_block_storage = recovery_block_storage.get();
        if (write_flag) {
            opts.write_token = &recovery_write_token;
        }

        const auto result = daemon::RecoverMissingHeaderMetadataRange(opts);
        if (!result.ok()) {
            std::cerr << "[DaemonApp] ❌ header-metadata recovery returned status: "
                      << StatusToString(result.status()) << std::endl;
            return false;
        }
        const auto& m = result.value();
        std::cout << "[DaemonApp] ✅ header-metadata recovery complete: final_status="
                  << m.final_status
                  << " scanned=" << m.scanned
                  << " already_ok=" << m.already_ok
                  << " recoverable=" << m.recoverable
                  << " recovered=" << m.recovered
                  << " failed=" << m.failed << std::endl;
        return m.final_status != "failed" && m.final_status != "scan_failed" &&
               m.final_status != "write_failed";
    };

    bool exit_after_header_metadata_recovery = false;
    if (!run_header_metadata_recovery_if_requested(exit_after_header_metadata_recovery)) {
        return false;
    }
    if (exit_after_header_metadata_recovery) {
        std::cout << "[DaemonApp] header-metadata recovery finished; exiting before service init."
                  << " Restart the daemon normally, or run undo rebuild next.\n";
        return false;
    }

    auto run_undo_rebuild_if_requested = [&](bool& should_exit_after) -> bool {
        should_exit_after = false;
        std::optional<std::string> range_arg;
        bool write_flag = false;
        std::optional<uint32_t> anchor_height;
        std::filesystem::path manifest_override;
        if (argc > 0 && argv != nullptr) {
            for (int i = 1; i < argc; i++) {
                std::string arg = argv[i];
                const std::string range_prefix = "--rebuild-undo-range=";
                const std::string anchor_prefix = "--rebuild-undo-anchor-height=";
                const std::string manifest_prefix = "--rebuild-undo-manifest=";
                if (arg.rfind(range_prefix, 0) == 0) {
                    range_arg = arg.substr(range_prefix.size());
                } else if (arg == "--rebuild-undo-write") {
                    write_flag = true;
                } else if (arg.rfind(anchor_prefix, 0) == 0) {
                    try {
                        anchor_height = static_cast<uint32_t>(
                            std::stoul(arg.substr(anchor_prefix.size())));
                    } catch (const std::exception&) {
                        std::cerr << "[DaemonApp] ❌ malformed "
                                  << anchor_prefix << " argument" << std::endl;
                        return false;
                    }
                } else if (arg.rfind(manifest_prefix, 0) == 0) {
                    manifest_override = arg.substr(manifest_prefix.size());
                }
            }
        }
        if (!range_arg.has_value()) {
            return true;  // flag not requested — normal startup continues
        }
        should_exit_after = true;

        uint32_t window_start = 0, window_end = 0;
        if (!parse_height_range(*range_arg, window_start, window_end,
                                "--rebuild-undo-range")) {
            return false;
        }

        std::cout << "\n";
        std::cout << "════════════════════════════════════════════════════════════════\n";
        std::cout << "🔧 OFFLINE UNDO-REBUILD REQUESTED\n";
        std::cout << "════════════════════════════════════════════════════════════════\n";
        std::cout << "Window: [" << window_start << ", " << window_end << "]\n";
        std::cout << "Anchor: ";
        if (anchor_height.has_value()) {
            std::cout << "height=" << *anchor_height << " (caller-provided)\n";
        } else {
            std::cout << "GENESIS (full replay into temp DB)\n";
        }
        std::cout << "Mode:   " << (write_flag ? "LIVE WRITES (--rebuild-undo-write)" : "DRY RUN (default)") << "\n";
        if (!write_flag) {
            std::cout << "        Pass --rebuild-undo-write to enable verified LIVE undo writes.\n";
        }
        std::cout << "Manifest: " << (manifest_override.empty()
            ? (data_dir_path / "rebuild_undo_manifest.json").string()
            : manifest_override.string()) << "\n";
        std::cout << "════════════════════════════════════════════════════════════════\n\n";

        auto rebuild_block_storage = std::make_unique<BlockStorage>();
        const auto bs_status = rebuild_block_storage->init(data_dir_path);
        if (bs_status != Status::Ok) {
            std::cerr << "[DaemonApp] ❌ Failed to init BlockStorage for undo-rebuild: "
                      << StatusToString(bs_status) << std::endl;
            return false;
        }

        daemon::UndoRebuildOptions opts;
        opts.datadir = data_dir_path;
        opts.window_start = window_start;
        opts.window_end = window_end;
        opts.anchor.height = anchor_height.value_or(0);
        opts.live_chain_db = chain_db_ptr;
        opts.live_block_storage = rebuild_block_storage.get();
        opts.dry_run = !write_flag;
        opts.manifest_path_override = manifest_override;

        const auto result = daemon::RunOfflineUndoRebuild(opts);
        if (!result.ok()) {
            std::cerr << "[DaemonApp] ❌ undo-rebuild returned status: "
                      << StatusToString(result.status())
                      << " — see manifest for per-height detail" << std::endl;
            return false;
        }
        const auto& m = result.value();
        std::cout << "[DaemonApp] ✅ undo-rebuild complete: final_status="
                  << m.final_status
                  << " rebuilt=" << m.rebuilt_count
                  << " verify_failed=" << m.verify_failed_count
                  << " already_ok=" << m.already_ok_count
                  << " holes_remaining=" << m.holes_count
                  << " missing_metadata=" << m.missing_metadata_count
                  << " blocked=" << m.blocked_count << std::endl;
        return true;
    };

    bool exit_after_undo_rebuild = false;
    if (!run_undo_rebuild_if_requested(exit_after_undo_rebuild)) {
        return false;
    }
    if (exit_after_undo_rebuild) {
        // Refuse to bring up normal services after an undo-rebuild run.
        // The chain_db_ has either been written-to in a verified
        // surgical way (live writes mode) OR not at all (dry run); either
        // way the operator should restart the daemon normally to bring
        // the node back up.
        std::cout << "[DaemonApp] undo-rebuild finished; exiting before service init."
                  << " Restart the daemon normally to resume operation.\n";
        return false;
    }

    auto run_reindex_if_requested = [&]() -> bool {
        bool do_reindex = false;
        bool do_reindex_chainstate = false;

        if (argc > 0 && argv != nullptr) {
            for (int i = 1; i < argc; i++) {
                std::string arg = argv[i];
                if (arg == "--reindex") {
                    do_reindex = true;
                } else if (arg == "--reindex-chainstate") {
                    do_reindex_chainstate = true;
                }
            }
        }

        std::string recovery_marker_error;
        const auto recovery_marker =
            daemon::ReadChainstateRecoveryMarker(data_dir_path, &recovery_marker_error);

        if (!do_reindex && !do_reindex_chainstate && recovery_marker.has_value()) {
            std::cout << "\n";
            std::cout << "════════════════════════════════════════════════════════════════\n";
            std::cout << "🛟 CHAINSTATE RECOVERY MARKER DETECTED\n";
            std::cout << "════════════════════════════════════════════════════════════════\n";
            std::cout << "Reason: " << recovery_marker->reason << "\n";
            std::cout << "Detected at unix time: " << recovery_marker->timestamp << "\n";
            if (daemon::kAutomaticChainstateRecoveryArmed) {
                do_reindex_chainstate = true;
                std::cout << "Action: running built-in --reindex-chainstate recovery\n";
            } else {
                std::cout << "Action: automatic replay is DISABLED by safety fuse; "
                             "start normally or run manual recovery explicitly\n";
            }
            std::cout << "════════════════════════════════════════════════════════════════\n";
            std::cout << "\n";
        } else if (!recovery_marker_error.empty()) {
            std::cerr << "[DaemonApp] ⚠️  Failed to read chainstate recovery marker: "
                      << recovery_marker_error << std::endl;
        }

        if (!do_reindex && !do_reindex_chainstate) {
            return true;
        }

        std::cout << "\n";
        std::cout << "════════════════════════════════════════════════════════════════\n";
        std::cout << "🔄 REINDEX OPERATION REQUESTED\n";
        std::cout << "════════════════════════════════════════════════════════════════\n";
        std::cout << "Mode: " << (do_reindex ? "Full reindex (--reindex)" : "Chainstate only (--reindex-chainstate)") << "\n";
        std::cout << "\n";

        std::unique_ptr<BlockStorage> block_storage = std::make_unique<BlockStorage>();
        auto storage_status = block_storage->init(data_dir_path);
        if (storage_status != Status::Ok) {
            std::cerr << "[DaemonApp] ❌ Failed to initialize BlockStorage for reindex: "
                      << StatusToString(storage_status) << std::endl;
            return false;
        }

        std::filesystem::path temp_chain_db_path = chain_db_path;
        temp_chain_db_path += ".reindex.tmp";
        const std::filesystem::path shielded_frontier_path =
            chain_db_path.parent_path() / "shielded_frontier.bin";
        std::filesystem::path temp_shielded_frontier_path = shielded_frontier_path;
        temp_shielded_frontier_path += ".reindex.tmp";
        const std::filesystem::path shielded_nullifier_db_path =
            chain_db_path.parent_path() / "shielded_nullifiers.db";
        std::filesystem::path temp_shielded_nullifier_db_path = shielded_nullifier_db_path;
        temp_shielded_nullifier_db_path += ".reindex.tmp";

        const auto ts = std::to_string(static_cast<long long>(std::time(nullptr)));
        std::filesystem::path backup_chain_db_path = chain_db_path;
        backup_chain_db_path += ".pre-reindex-" + ts;
        std::filesystem::path backup_shielded_frontier_path = shielded_frontier_path;
        backup_shielded_frontier_path += ".pre-reindex-" + ts;
        std::filesystem::path backup_shielded_nullifier_db_path = shielded_nullifier_db_path;
        backup_shielded_nullifier_db_path += ".pre-reindex-" + ts;

        std::error_code fs_error;
        std::filesystem::remove_all(temp_chain_db_path, fs_error);
        for (const char* suffix : {".upgrade-candidate", ".upgrade-state", ".upgrade-state.tmp", ".legacy-v1"}) {
            fs_error.clear();
            std::filesystem::remove_all(temp_chain_db_path.string() + suffix, fs_error);
        }
        fs_error.clear();
        std::filesystem::remove_all(temp_shielded_frontier_path, fs_error);
        fs_error.clear();
        std::filesystem::remove_all(temp_shielded_nullifier_db_path, fs_error);
        fs_error.clear();
        std::filesystem::remove(temp_shielded_nullifier_db_path.string() + "-wal", fs_error);
        fs_error.clear();
        std::filesystem::remove(temp_shielded_nullifier_db_path.string() + "-shm", fs_error);
        fs_error.clear();

        auto rebuilt_chain_db = std::make_unique<ChainDB>();
        auto rebuilt_status = rebuilt_chain_db->init(temp_chain_db_path);
        if (rebuilt_status != Status::Ok) {
            std::cerr << "[DaemonApp] ❌ Failed to initialize temporary ChainDB for reindex: "
                      << StatusToString(rebuilt_status) << std::endl;
            return false;
        }



        consensus::BlockReindexer::Config reindex_config;
        reindex_config.mode = do_reindex
            ? consensus::BlockReindexer::Mode::FULL
            : consensus::BlockReindexer::Mode::CHAINSTATE_ONLY;
        reindex_config.use_assumevalid = true;
        reindex_config.progress_interval = 1000;
        reindex_config.shielded_frontier_output_path = temp_shielded_frontier_path;
        reindex_config.shielded_nullifier_db_path = temp_shielded_nullifier_db_path;
        reindex_config.utreexo_checkpoint_interval =
            GetConfig().utreexo_checkpoint_interval;

        auto reindex_result = [&]() -> StatusOr<consensus::BlockReindexer::Stats> {
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
            // Preserve delivery chronology even when a reorg returned the tip
            // below activation. A missing log at an active tip is not permission
            // to fabricate a new origin or reset wallet checkpoints.
            std::string head;
            const auto retained = chain_db_->getRaw("runtime_orchard_outbox:v1:head", head);
            if (retained != Status::Ok && retained != Status::NotFound) return retained;
            const auto old_tip = chain_db_->getTip();
            if (!old_tip.ok()) {
                if (old_tip.status() != Status::NotFound || retained == Status::Ok) {
                    return old_tip.status();
                }
                // A raw-block-only datadir has no chainstate tip yet; the
                // ordinary reindexer must be allowed to reconstruct it.
            }
            if (retained == Status::Ok || (old_tip.ok() && old_tip->height >= 0 &&
                uint64_t(old_tip->height) >= Params().orchard_activation_height)) {
                ChainWriteToken reindex_token;
                return OrchardReindexOwner::Run(*chain_db_, *rebuilt_chain_db, reindex_token,
                    *block_storage, data_dir_path, temp_chain_db_path, reindex_config);
            }
#endif
            consensus::BlockReindexer reindexer(data_dir_path, rebuilt_chain_db.get(), block_storage.get(), reindex_config);
            return reindexer.execute();
        }();
        if (!reindex_result.ok()) {
            std::cerr << "[DaemonApp] ❌ Reindex failed with status: "
                      << StatusToString(reindex_result.status()) << std::endl;
            rebuilt_chain_db->close();
            std::filesystem::remove_all(temp_chain_db_path, fs_error);
            fs_error.clear();
            std::filesystem::remove_all(temp_shielded_frontier_path, fs_error);
            fs_error.clear();
            std::filesystem::remove_all(temp_shielded_nullifier_db_path, fs_error);
            fs_error.clear();
            std::filesystem::remove(temp_shielded_nullifier_db_path.string() + "-wal", fs_error);
            fs_error.clear();
            std::filesystem::remove(temp_shielded_nullifier_db_path.string() + "-shm", fs_error);
            return false;
        }

        const auto& stats = reindex_result.value();
        if (!stats.success) {
            std::cerr << "[DaemonApp] ❌ Reindex failed: " << stats.error << std::endl;
            rebuilt_chain_db->close();
            std::filesystem::remove_all(temp_chain_db_path, fs_error);
            fs_error.clear();
            std::filesystem::remove_all(temp_shielded_frontier_path, fs_error);
            fs_error.clear();
            std::filesystem::remove_all(temp_shielded_nullifier_db_path, fs_error);
            fs_error.clear();
            std::filesystem::remove(temp_shielded_nullifier_db_path.string() + "-wal", fs_error);
            fs_error.clear();
            std::filesystem::remove(temp_shielded_nullifier_db_path.string() + "-shm", fs_error);
            return false;
        }

        rebuilt_chain_db->close();
        chain_db_->close();

        // The plain reindexer rebuilds a legacy-layout store; below Orchard
        // activation that would undo the startup upgrade and stop the node at
        // the activation block. Upgrade the rebuilt copy before promotion.
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
        if (automatic_storage_upgrade_ && Params().orchard_activation_height != UINT32_MAX &&
            !GetConfig().utreexo_stateless) {
            try {
                const auto upgrade = daemon::EnsureSeparatedShieldedLayout(
                    data_dir_path, temp_chain_db_path, storage_upgrade_after_phase_, storage_upgrade_available_bytes_);
                if (upgrade.outcome == daemon::StorageUpgradeOutcome::Upgraded) {
                    ctx_.orchard_storage_upgrade_issue->store(daemon::StorageUpgradeIssue::None);
                    // The live store is the reindex backup; the rebuilt legacy copy is not needed.
                    std::filesystem::remove_all(temp_chain_db_path.string() + ".legacy-v1", fs_error);
                    fs_error.clear();
                    std::cout << "[DaemonApp] ✅ Reindexed store upgraded to the separated shielded-state layout" << std::endl;
                } else if (upgrade.outcome == daemon::StorageUpgradeOutcome::Refused) {
                    ctx_.orchard_storage_upgrade_issue->store(daemon::ClassifyStorageUpgradeIssue(upgrade.detail));
                    std::cerr << "[DaemonApp] ⚠️  Reindexed store upgrade refused (" << upgrade.detail
                              << "); retried on the next start" << std::endl;
                }
            } catch (const std::exception& e) {
                ctx_.orchard_storage_upgrade_issue->store(daemon::ClassifyStorageUpgradeIssue(e.what()));
                std::cerr << "[DaemonApp] ⚠️  Reindexed store upgrade failed: " << e.what() << std::endl;
            }
        }

#endif

        struct ReindexPromotion {
            std::filesystem::path live_path;
            std::filesystem::path temp_path;
            std::filesystem::path backup_path;
            bool had_existing = false;
            bool sqlite_sidecars = false;
            std::string label;
        };

        std::vector<ReindexPromotion> promotions;
        std::vector<ReindexPromotionJournalEntry> promotion_journal_entries;
        auto rollback_promotions = [&](const std::vector<ReindexPromotion>& completed) {
            for (auto it = completed.rbegin(); it != completed.rend(); ++it) {
                std::filesystem::remove_all(it->live_path, fs_error);
                fs_error.clear();
                if (it->sqlite_sidecars) {
                    std::filesystem::remove(it->live_path.string() + "-wal", fs_error);
                    fs_error.clear();
                    std::filesystem::remove(it->live_path.string() + "-shm", fs_error);
                    fs_error.clear();
                }
                if (it->had_existing) {
                    std::filesystem::rename(it->backup_path, it->live_path, fs_error);
                    if (fs_error) {
                        std::cerr << "[DaemonApp] ❌ Failed to restore " << it->label
                                  << " after reindex promotion failure: " << fs_error.message() << std::endl;
                        fs_error.clear();
                    }
                    if (it->sqlite_sidecars) {
                        std::filesystem::rename(it->backup_path.string() + "-wal",
                                                it->live_path.string() + "-wal", fs_error);
                        fs_error.clear();
                        std::filesystem::rename(it->backup_path.string() + "-shm",
                                                it->live_path.string() + "-shm", fs_error);
                        fs_error.clear();
                    }
                }
            }
        };

        auto promote_reindex_path = [&](const std::filesystem::path& live_path,
                                        const std::filesystem::path& temp_path,
                                        const std::filesystem::path& backup_path,
                                        const std::string& label,
                                        bool sqlite_sidecars = false) -> bool {
            if (!std::filesystem::exists(temp_path)) {
                return true;
            }

            ReindexPromotion promotion;
            promotion.live_path = live_path;
            promotion.temp_path = temp_path;
            promotion.backup_path = backup_path;
            promotion.had_existing = std::filesystem::exists(live_path);
            promotion.sqlite_sidecars = sqlite_sidecars;
            promotion.label = label;

            if (promotion.had_existing) {
                std::filesystem::rename(live_path, backup_path, fs_error);
                if (fs_error) {
                    std::cerr << "[DaemonApp] ❌ Failed to move existing " << label
                              << " aside before swap: " << fs_error.message() << std::endl;
                    fs_error.clear();
                    return false;
                }
                if (sqlite_sidecars) {
                    if (!RenameSqliteSidecarsIfPresent(live_path, backup_path, fs_error)) {
                        std::cerr << "[DaemonApp] ❌ Failed to move existing " << label
                                  << " SQLite sidecars aside before swap: " << fs_error.message() << std::endl;
                        fs_error.clear();
                        return false;
                    }
                }
            }

            dinero::testing::MaybeAbortAt("after_reindex_backup_before_promote",
                                          dinero::Params().network_id == "regtest");

            std::filesystem::rename(temp_path, live_path, fs_error);
            if (fs_error) {
                std::cerr << "[DaemonApp] ❌ Failed to promote rebuilt " << label
                          << " into place: " << fs_error.message() << std::endl;
                fs_error.clear();
                if (promotion.had_existing) {
                    std::filesystem::rename(backup_path, live_path, fs_error);
                    fs_error.clear();
                    if (sqlite_sidecars) {
                        RenameSqliteSidecarsIfPresent(backup_path, live_path, fs_error);
                        fs_error.clear();
                    }
                }
                return false;
            }

            if (sqlite_sidecars &&
                !RenameSqliteSidecarsIfPresent(temp_path, live_path, fs_error)) {
                std::cerr << "[DaemonApp] ❌ Failed to promote rebuilt " << label
                          << " SQLite sidecars into place: " << fs_error.message() << std::endl;
                fs_error.clear();
                return false;
            }

            promotions.push_back(std::move(promotion));
            return true;
        };

        if (std::filesystem::exists(temp_chain_db_path) ||
            std::filesystem::exists(temp_shielded_frontier_path) ||
            std::filesystem::exists(temp_shielded_nullifier_db_path)) {
            promotion_journal_entries.push_back(
                {"ChainDB", chain_db_path, temp_chain_db_path, backup_chain_db_path, false});
            promotion_journal_entries.push_back(
                {"shielded frontier", shielded_frontier_path, temp_shielded_frontier_path,
                 backup_shielded_frontier_path, false});
            promotion_journal_entries.push_back(
                {"shielded nullifier DB", shielded_nullifier_db_path, temp_shielded_nullifier_db_path,
                 backup_shielded_nullifier_db_path, true});

            std::string journal_error;
            if (!WriteReindexPromotionJournal(ReindexPromotionJournalPath(data_dir_path),
                                             promotion_journal_entries,
                                             &journal_error)) {
                std::cerr << "[DaemonApp] ❌ Failed to write reindex promotion journal: "
                          << journal_error << std::endl;
                return false;
            }
        }

        if (!promote_reindex_path(chain_db_path, temp_chain_db_path, backup_chain_db_path, "ChainDB")) {
            rollback_promotions(promotions);
            return false;
        }
        if (!promote_reindex_path(shielded_frontier_path, temp_shielded_frontier_path,
                                  backup_shielded_frontier_path, "shielded frontier")) {
            rollback_promotions(promotions);
            return false;
        }
        if (!promote_reindex_path(shielded_nullifier_db_path, temp_shielded_nullifier_db_path,
                                  backup_shielded_nullifier_db_path, "shielded nullifier DB", true)) {
            rollback_promotions(promotions);
            return false;
        }

        auto reopen_status = chain_db_->init(chain_db_path);
        if (reopen_status != Status::Ok) {
            std::cerr << "[DaemonApp] ❌ Failed to reopen rebuilt ChainDB: "
                      << StatusToString(reopen_status) << std::endl;
            chain_db_->close();
            rollback_promotions(promotions);
            auto restore_status = chain_db_->init(chain_db_path);
            if (restore_status != Status::Ok) {
                std::cerr << "[DaemonApp] ❌ Failed to reopen restored ChainDB: "
                          << StatusToString(restore_status) << std::endl;
            }
            return false;
        }

        std::filesystem::remove(ReindexPromotionJournalPath(data_dir_path), fs_error);
        fs_error.clear();



        chain_db_ptr = chain_db_.get();

        if (recovery_marker.has_value()) {
            std::string clear_error;
            if (!daemon::ClearChainstateRecoveryMarker(data_dir_path, &clear_error)) {
                std::cerr << "[DaemonApp] ⚠️  Reindex succeeded, but failed to clear chainstate recovery marker: "
                          << clear_error << std::endl;
            } else {
                std::cout << "[DaemonApp] ✅ Cleared chainstate recovery marker after successful rebuild\n";
            }
        }

        // ═══════════════════════════════════════════════════════════════════════════
        // Post-reindex UTXOIndex hygiene
        // ═══════════════════════════════════════════════════════════════════════════
        // The reindex rebuilds canonical ChainDB + Utreexo + shielded state,
        // but the UTXOIndex (blockchain/utxo)
        // is untouched. If a `reorg_in_progress` marker was set before the
        // reindex (by ActivateBestChain starting a reorg that was interrupted,
        // which is exactly what triggers an automatic reindex in the first
        // place), that marker persists into the freshly-rebuilt chainstate.
        //
        // ChainstateService::Init then reads the stale marker and fires its
        // consistency check even though the recovered chainstate is already
        // canonical again.
        //
        // Since the reindex has produced a complete fresh chainstate from the
        // archival block files, any prior "reorg in progress" state is stale
        // and should be cleared.
        //
        // See also: include/daemon/chainstate_recovery_marker.h (Apr 18 2026
        // comment documenting this failure mode).
        // ═══════════════════════════════════════════════════════════════════════════
        {
            const std::filesystem::path utxo_index_path =
                chain_db_path.parent_path() / "utxo";
            if (std::filesystem::exists(utxo_index_path)) {
                try {
                    UTXOIndex post_reindex_index(utxo_index_path.string());
                    if (post_reindex_index.Initialize()) {
                        if (post_reindex_index.GetMetadata("reorg_in_progress").has_value()) {
                            if (post_reindex_index.DeleteMetadata("reorg_in_progress")) {
                                std::cout << "[DaemonApp] ✅ Cleared stale reorg_in_progress marker from UTXOIndex after reindex\n";
                            } else {
                                std::cerr << "[DaemonApp] ⚠️  Failed to clear reorg_in_progress marker from UTXOIndex post-reindex\n";
                            }
                        }
                    }
                } catch (const std::exception& e) {
                    std::cerr << "[DaemonApp] ⚠️  Unable to access UTXOIndex post-reindex: "
                              << e.what() << std::endl;
                }
            }
        }

        std::cout << "\n";
        std::cout << "════════════════════════════════════════════════════════════════\n";
        std::cout << "✅ REINDEX COMPLETE\n";
        std::cout << "════════════════════════════════════════════════════════════════\n";
        std::cout << "Blocks processed: " << stats.blocks_processed << "\n";
        std::cout << "Files scanned: " << stats.files_scanned << "\n";
        std::cout << "UTXOs created: " << stats.utxos_created << "\n";
        std::cout << "UTXOs spent: " << stats.utxos_spent << "\n";
        std::cout << "Total bytes: " << stats.total_bytes << "\n";
        std::cout << "Duration: " << (stats.duration_ms / 1000.0) << " seconds\n";
        if (std::filesystem::exists(backup_chain_db_path)) {
            std::cout << "Previous ChainDB backup: " << backup_chain_db_path.string() << "\n";
        }
        std::cout << "════════════════════════════════════════════════════════════════\n";
        std::cout << "\n";
        return true;
    };

    if (!run_reindex_if_requested()) {
        return false;
    }

    // Temporary archival reader used during startup backfills before the
    // long-lived runtime BlockStorage is initialized.

    {
        std::string startup_datadir_str = ctx_.config->GetString("datadir", "~/.dinero");
        if (!startup_datadir_str.empty() && startup_datadir_str[0] == '~') {
            const char* home = std::getenv("HOME");
            if (home) {
                if (startup_datadir_str.size() == 1) startup_datadir_str = home;
                else if (startup_datadir_str[1] == '/') startup_datadir_str = std::string(home) + startup_datadir_str.substr(1);
            }
        }
        std::filesystem::path startup_datadir = startup_datadir_str;
        startup_block_storage = std::make_unique<BlockStorage>();
        auto startup_storage_status = startup_block_storage->init(startup_datadir);
        if (startup_storage_status != Status::Ok) {
            std::cerr << "[DaemonApp] ⚠️ Failed to initialize startup BlockStorage reader: "
                      << StatusToString(startup_storage_status) << std::endl;
            startup_block_storage.reset();
        }
    }


    // ═══════════════════════════════════════════════════════════════════════════
    // Phase E.1.a: Startup Consistency Validation
    // ═══════════════════════════════════════════════════════════════════════════
    // CRITICAL: Validate chain state consistency before accepting blocks
    // This catches corruption from power loss, disk errors, or torn writes
    //
    // TODO: Re-enable after fixing startup_validator.cpp API mismatches
    // (Temporarily disabled to allow Phase E.2.b testing)
    /*
    {
        std::cout << "\n";
        std::cout << "════════════════════════════════════════════════════════════════\n";
        std::cout << "🔍 STARTUP CONSISTENCY VALIDATION (Phase E.1)\n";
        std::cout << "════════════════════════════════════════════════════════════════\n";

        consensus::StartupValidator validator(chain_db_ptr);
        auto status = validator.Validate();

        // Show validation report
        std::cout << validator.GetValidationReport();

        // Handle validation result
        if (status.result == consensus::StartupValidationResult::FATAL) {
            std::cerr << "\n❌ FATAL ERROR: " << status.message << "\n";
            std::cerr << "   " << status.guidance << "\n\n";
            return false;  // chain_db_ cleaned up by unique_ptr
        }

        if (status.result == consensus::StartupValidationResult::NEEDS_REINDEX) {
            // Check if --reindex flag was passed
            bool reindex_requested = false;
            if (argc > 0 && argv != nullptr) {
                for (int i = 1; i < argc; i++) {
                    std::string arg = argv[i];
                    if (arg == "--reindex" || arg == "--reindex-chainstate") {
                        reindex_requested = true;
                        break;
                    }
                }
            }

            if (!reindex_requested) {
                std::cerr << "\n⚠️  VALIDATION FAILED: " << status.message << "\n";
                std::cerr << "   " << status.guidance << "\n";
                std::cerr << "\n   Run daemon with --reindex to rebuild chain state.\n\n";
                return false;  // chain_db_ cleaned up by unique_ptr
            }

            // Reindex was requested, will proceed to reindex below
            std::cout << "\n✅ Validation detected corruption, but --reindex was passed.\n";
            std::cout << "   Continuing to reindex operation...\n\n";
        }

        if (status.result == consensus::StartupValidationResult::RECOVERED) {
            std::cout << "\n🔄 RECOVERED: " << status.message << "\n";
            std::cout << "   " << status.guidance << "\n";
            std::cout << "   Node recovered automatically, continuing startup.\n\n";
        }

        if (status.result == consensus::StartupValidationResult::OK) {
            std::cout << "\n✅ All consistency checks passed. Continuing startup...\n\n";
        }
    }
    */

    // Initialize genesis block if chain is empty
    try {
        auto* db = chain_db_ptr;  // Phase 39: Direct access (ChainManager deleted)
        auto tip_result = db->getTip();

        // Check if chain is empty (no tip or tip is all zeros)
        bool chain_is_empty = (tip_result.status() != Status::Ok) ||
                             (tip_result.value().height == 0 &&
                              tip_result.value().hash == uint256::FromHexUnsafe(std::string(64, '0')));

        if (chain_is_empty) {
            std::cout << "[DaemonApp] Chain is empty, initializing genesis block..." << std::endl;

            // Call genesis initialization (creates genesis block at height 0)
            bool genesis_ok = InitializeGenesis(db, startup_block_storage.get(), nullptr);

            if (!genesis_ok) {
                std::cerr << "[DaemonApp] ❌ Failed to initialize genesis block" << std::endl;
                return false;
            }

            std::cout << "[DaemonApp] ✅ Genesis block initialized" << std::endl;

            // CRITICAL: After genesis init, manually create BlockIndex for genesis
            // WORKAROUND: getTip() has issues reading immediately after setTip()
            // So we directly create the BlockIndex from the known genesis params
            const auto& params = Params();
            uint256 genesis_hash = uint256::FromHexUnsafe(params.genesis.genesisHashHex);

            // Phase 41: Create genesis BlockIndex and activate
            dinero::BlockHeader genesis_header;
            genesis_header.version = params.genesis.nVersion;
            genesis_header.prev_block_hash = uint256();  // Zero hash (no parent)
            genesis_header.merkle_root = uint256::FromHexUnsafe(params.genesis.merkleRootHex);
            genesis_header.timestamp = params.genesis.nTime;
            genesis_header.difficulty = params.genesis.nBits;
            genesis_header.nonce = params.genesis.nNonce;

            // Add genesis to BlockIndex graph
            auto chainstate = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx_.chainstate);
            if (chainstate) {
                auto* genesis_index = chainstate->AddBlockIndex(genesis_header, 0);
                if (genesis_index) {
                    // Mark genesis as fully validated
                    genesis_index->status = dinero::BLOCK_VALID_SCRIPTS |
                                           dinero::BLOCK_VALID_TRANSACTIONS |
                                           dinero::BLOCK_VALID_CHAIN;

                    // Add as candidate tip
                    chainstate->AddCandidate(genesis_index);

                    // Activate genesis block
                    chainstate->ActivateBestChain();

                    std::cout << "[DaemonApp] ✅ Genesis BlockIndex created and activated" << std::endl;
                } else {
                    std::cout << "[DaemonApp] ⚠️  Failed to create genesis BlockIndex" << std::endl;
                }
            } else {
                std::cout << "[DaemonApp] ✅ Genesis block inserted (BlockIndex creation skipped)" << std::endl;
            }
        } else {
            std::cout << "[DaemonApp] ✅ Chain already initialized (height="
                     << tip_result.value().height << ")" << std::endl;

            // Phase 41: Rebuild BlockIndex graph from ChainDB
            // Walk the chain from genesis to tip, creating BlockIndex entries
            auto chainstate = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx_.chainstate);
            if (chainstate) {
                uint32_t current_height = tip_result.value().height;
                std::cout << "[DaemonApp] Rebuilding BlockIndex graph from height 0 to " << current_height << "..." << std::endl;

                // Load blocks from ChainDB and create BlockIndex entries
                for (uint32_t h = 0; h <= current_height; ++h) {
                    // Get block hash by height
                    auto hash_result = chain_db_ptr->getBlockHashByHeight(h);
                    if (hash_result.status() != dinero::Status::Ok) {
                        continue; // Skip missing blocks
                    }

                    // Get block by hash
                    auto block_result = storage::ReadArchivalBlock(
                        *chain_db_ptr,
                        startup_block_storage.get(),
                        hash_result.value());
                    if (block_result.status() == dinero::Status::Ok) {
                        const auto& block = block_result.value();

                        // Create header from block
                        dinero::BlockHeader header;
                        header.version = block.header.version;
                        header.prev_block_hash = block.header.prev_block_hash;
                        header.merkle_root = block.header.merkle_root;
                        header.timestamp = block.header.timestamp;
                        header.difficulty = block.header.difficulty;
                        header.nonce = block.header.nonce;

                        // Add to BlockIndex
                        auto* block_index = chainstate->AddBlockIndex(header, h);
                        if (block_index) {
                            block_index->status = dinero::BLOCK_VALID_SCRIPTS |
                                                 dinero::BLOCK_VALID_TRANSACTIONS |
                                                 dinero::BLOCK_VALID_CHAIN;
                        }
                    }

                    // Progress indicator every 1000 blocks
                    if (h % 1000 == 0 && h > 0) {
                        std::cout << "  ...loaded " << h << " blocks" << std::endl;
                    }
                }

                // Set the tip as candidate
                const auto& tip = tip_result.value();
                auto* tip_index = chainstate->FindBlockIndex(tip.hash);
                if (tip_index) {
                    chainstate->AddCandidate(tip_index);
                    chainstate->ActivateBestChain();
                    std::cout << "[DaemonApp] ✅ BlockIndex graph rebuilt and tip activated" << std::endl;
                }
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "[DaemonApp] ❌ Exception during genesis initialization: " << e.what() << std::endl;
        return false;
    }
    } // Full/legacy startup only. Compact storage must reach its authenticated owner untouched.

    // Phase 39: Create ChainstateService and pass it the ChainDB
    chainstate->setOwnedChainDB(chain_db_);
    if (automatic_storage_upgrade_ && locked_datadir_guard_ &&
        GetConfig().sync_profile == "ios_utreexo") {
        chainstate->SetPostConnectStorageCleanup([data_dir_path, chain_db_path,
                                                after_phase = storage_upgrade_after_phase_] {
            daemon::RetirePhoneStorageRollback(data_dir_path, chain_db_path, "ios_utreexo", after_phase);
            return true;
        });
    }
    chainstate->setPoolManager(pool_manager_runtime_);
    if(pool_manager_runtime_)pool_manager_runtime_->setChainstateSource(chainstate);

    // Phase 8: Set validation mode based on config
    if (GetConfig().utreexo_stateless) {
        chainstate->setValidationMode(consensus::ValidationMode::STATELESS);
        std::cout << "[DaemonApp] ✅ Validation mode: STATELESS (Utreexo proof-based)" << std::endl;
    } else {
        chainstate->setValidationMode(consensus::ValidationMode::STATEFUL);
        std::cout << "[DaemonApp] ✅ Validation mode: STATEFUL (UTXO database)" << std::endl;
    }

    ctx_.chainstate = chainstate;
    services_.push_back(chainstate);

    auto mempool = std::make_shared<MempoolService>();
    ctx_.mempool = mempool;
    services_.push_back(mempool);

    // Step 5: Wire up ITxIngress and IBlockTemplateSource interfaces
    // MempoolService implements both interfaces
    ctx_.tx_ingress = mempool.get();
    ctx_.block_template_source = mempool.get();
    std::cout << "[DaemonApp] Step 5: ITxIngress and IBlockTemplateSource wired to MempoolService" << std::endl;

    // Step 5: Create BlockIngressService (IBlockIngress implementation)
    auto block_ingress = std::make_shared<BlockIngressService>();
    ctx_.block_ingress = block_ingress.get();
    services_.push_back(block_ingress);
    std::cout << "[DaemonApp] Step 5: IBlockIngress wired to BlockIngressService" << std::endl;

    // Phase C: Create BlockAssembler (belongs to consensus layer)
    // BlockAssembler creates block templates for mining
    // Dependencies: ChainDB (for chain tip, difficulty)
    // Will be injected into MiningManager during mining service Init()
    // NOTE: Mempool is wired AFTER services Init() in Start() - see wireBlockAssemblerMempool()
    std::cout << "[DaemonApp] Phase C: Creating BlockAssembler (block template assembly)" << std::endl;
    ctx_.block_assembler = std::make_unique<BlockAssembler>(chain_db_ptr);
    std::cout << "[DaemonApp] ✅ BlockAssembler created (mempool wiring deferred to Start)" << std::endl;

    auto wallet = std::make_shared<WalletService>();
    ctx_.wallet = wallet;
    services_.push_back(wallet);

    // 🛡️ Phase 5: Network & Protocol Hardening (November 11, 2025)

    // Phase 5D: Peer scoring and DoS protection
    // Replaces g_peer_scoring global - provides banscore-based reputation system
    auto peer_scoring = std::make_shared<daemon::PeerScoringService>();
    ctx_.peer_scoring = peer_scoring;
    services_.push_back(peer_scoring);
    std::cout << "[DaemonApp] ✅ PeerScoring service registered (DoS protection)" << std::endl;

    // Phase 5A: Headers-first sync
    // Replaces g_headers_sync global - provides efficient blockchain synchronization
    auto headers_sync = std::make_shared<daemon::HeadersSyncService>();
    ctx_.headers_sync = headers_sync;
    services_.push_back(headers_sync);
    std::cout << "[DaemonApp] ✅ HeadersSync service registered (headers-first sync)" << std::endl;

    // Phase 5B: Compact block relay (BIP152)
    // Replaces g_compact_blocks global - provides 90% bandwidth reduction
    auto compact_blocks = std::make_shared<daemon::CompactBlockService>();
    ctx_.compact_blocks = compact_blocks;
    services_.push_back(compact_blocks);
    std::cout << "[DaemonApp] ✅ CompactBlocks service registered (BIP152 relay)" << std::endl;

    // Phase 5C: Address manager and peer selection
    // Replaces g_addrman global - provides peer discovery and intelligent selection
    auto address_manager = std::make_shared<daemon::AddressManagerService>();
    ctx_.address_manager = address_manager;
    services_.push_back(address_manager);
    std::cout << "[DaemonApp] ✅ AddressManager service registered (peer discovery)" << std::endl;

    // Phase 5E: RBF (Replace-By-Fee) policy
    // Provides transaction replacement rules and fee increment requirements
    auto rbf_policy = std::make_shared<daemon::RBFPolicyService>();
    ctx_.rbf_policy = rbf_policy;
    services_.push_back(rbf_policy);
    std::cout << "[DaemonApp] ✅ RBFPolicy service registered (Replace-By-Fee)" << std::endl;

    // 🚀 Phase 6B: Parallel Validation & Pipelining (November 11, 2025)
    // Two-phase block validation: parallel script checks + serial UTXO updates
    // Expected: 1.5-2× faster validation for blocks with 20+ transactions

    // Step 1: Initialize chainstate guard (thread-safe UTXO access)
    auto chainstate_guard = std::make_shared<dinero::consensus::ChainstateGuard>();
    ctx_.chainstate_guard = chainstate_guard;
    std::cout << "[DaemonApp] ✅ ChainstateGuard initialized (thread-safe UTXO access)" << std::endl;

    // 🛡️ Phase E.2.d / E.3.1: Initialize CPU Budget Monitor
    // Tracks validation CPU usage and enforces timeouts to prevent DoS
    dinero::consensus::CPUBudgetConfig cpu_config;
    cpu_config.max_script_validation_ms = 100;      // 100ms per script
    cpu_config.max_block_validation_ms = 30000;     // 30s per block
    cpu_config.max_signature_verification_ms = 50;  // 50ms per signature
    cpu_config.enable_script_timeout = true;
    cpu_config.enable_block_timeout = true;
    cpu_config.enable_signature_timeout = true;

    ctx_.cpu_monitor = std::make_unique<dinero::consensus::CPUBudgetMonitor>(cpu_config);
    std::cout << "[DaemonApp] ✅ CPUBudgetMonitor initialized (script: " << cpu_config.max_script_validation_ms
              << "ms, block: " << cpu_config.max_block_validation_ms << "ms)" << std::endl;

    // 🛡️ Phase E.2.b: Initialize Disk Space Monitor
    // Get datadir for disk monitoring
    std::string disk_datadir = ctx_.config ?
        std::dynamic_pointer_cast<ConfigService>(ctx_.config)->DataDir() :
        "./dinero_data";

    dinero::storage::DiskLimitsConfig disk_config;
    disk_config.min_free_bytes = 1024ULL * 1024 * 1024;  // 1 GB minimum
    disk_config.min_free_percent = 5.0;  // 5% minimum
    disk_config.low_space_threshold_bytes = 5ULL * 1024 * 1024 * 1024;  // 5 GB warning
    disk_config.low_space_threshold_percent = 10.0;  // 10% warning

    ctx_.disk_monitor = std::make_unique<dinero::storage::DiskSpaceMonitor>(disk_datadir, disk_config);
    std::cout << "[DaemonApp] ✅ DiskSpaceMonitor initialized (datadir: " << disk_datadir
              << ", min_free: 1GB)" << std::endl;

    // 🧹 Phase 34.8: Initialize Prune Service
    ctx_.prune = std::make_shared<dinero::daemon::PruneService>();
    auto initialize_pruning = [&]() {
    ctx_.prune->Init(ctx_);

    // Configure PruneService from CLI flags
    if (ctx_.prune && ctx_.config) {
        dinero::daemon::PruneConfig prune_cfg;

        // Check -prune flag
        // Archival guard: if --archival is set (default for controlled nodes),
        // pruning is permanently disabled regardless of -prune flag.
        // This prevents accidental data loss on seed nodes.
        const bool archival_mode = ctx_.config->GetBool("storage.archival", true);

        std::string prune_val = ctx_.config->GetString("storage.prune_target", "");
        if (!prune_val.empty()) {
            if (archival_mode) {
                g_logger.warn("[Pruning] -prune flag IGNORED: node is in archival mode (default). "
                              "Use --no-archival to explicitly allow pruning.");
            } else {
                uint32_t keep_blocks = static_cast<uint32_t>(std::stoul(prune_val));
                if (keep_blocks > 0 && keep_blocks < 288) {
                    g_logger.warn("[Pruning] -prune value below minimum, using 288");
                    keep_blocks = 288;
                }
                prune_cfg.enabled = true;
                prune_cfg.keep_blocks = keep_blocks;
                g_logger.info("[Pruning] Enabled: keep " + std::to_string(keep_blocks) + " blocks");
            }
        }

        if (archival_mode) {
            prune_cfg.enabled = false;
            g_logger.info("[Pruning] Archival mode (default): keeping ALL blocks and blk*.dat files permanently");
        }

        ctx_.prune->setConfig(prune_cfg);
    }
    std::cout << "[DaemonApp] ✅ PruneService initialized" << std::endl;
    };
    // PruneService::Init can repair persisted block-index flags. Root-only
    // storage must authenticate before this or any pruning configuration write.
    if (!compact_snapshot_reopen) initialize_pruning();

    // 🛡️ Phase E.2.c: Initialize Network Limits Monitor
    // NOTE: NetworkLimitsMonitor requires P2P internal components (ConnectionManager, RateLimiter, PeerScoringManager)
    // These are owned by P2PService and not directly accessible during DaemonContext initialization.
    // Network monitoring will be wired after P2PService initialization in Start().
    // For now, network status in RPC will return safe defaults.

    // Note: ParallelBlockValidator initialization moved to Start() after service Init()
    // (needs UTXO index which is only available after chainstate->Init())

    // 🔗 Phase N: Headers-First Blockchain Synchronization
    std::cout << "[DaemonApp] Phase N: Headers-first blockchain sync" << std::endl;

    // Get datadir for header storage
    std::string datadir = ctx_.config ?
        std::dynamic_pointer_cast<ConfigService>(ctx_.config)->DataDir() :
        "./dinero_data";

    // Initialize HeaderStore (persistent header storage)
    auto header_store = std::make_shared<dinero::consensus::HeaderStore>(datadir + "/headers");
    if (GetConfig().sync_profile == "ios_utreexo") {
        // Phones: a 4 MB buffer preallocates ~4.4 MB of WAL instead of ~70 MB.
        header_store->SetWriteBufferBytes(4u << 20);
    }
    if (!header_store->Open()) {
        std::cerr << "[DaemonApp] ❌ Failed to open header store" << std::endl;
        return false;
    }
    ctx_.header_store = header_store;
    std::cout << "[DaemonApp] ✅ HeaderStore initialized (" << datadir << "/headers)" << std::endl;

    // ChainDB invalidity is authoritative. Load it before HeaderStore's
    // retention trim, otherwise the lower-work valid sibling could be
    // discarded while the failed max-work branch survives a restart.
    std::vector<uint256> failed_header_roots;
    if (chain_db_ptr) {
        const auto status = chain_db_ptr->forEachHeaderMetadataStrict(
            [&](const uint256& hash, const ChainDB::PersistedHeaderMetadata& metadata) {
                if (metadata.status_flags & (BLOCK_FAILED_VALID | BLOCK_FAILED_CHILD)) {
                    failed_header_roots.push_back(hash);
                }
                return true;
            });
        if (status != Status::Ok) {
            std::cerr << "[DaemonApp] Failed to read persisted invalid header status" << std::endl;
            return false;
        }
    }

    // Initialize HeaderChainSelector (consensus logic)
    auto header_chain = std::make_shared<dinero::consensus::HeaderChainSelector>(
        header_store.get(), failed_header_roots);
    ctx_.header_chain = header_chain;
    std::cout << "[DaemonApp] ✅ HeaderChainSelector initialized" << std::endl;

    const bool has_legacy_entries = header_store->HasLegacyEntries();
    const bool schema_recovery_required = header_store->NeedsSchemaRecovery();
    if (has_legacy_entries || schema_recovery_required) {
        if (compact_snapshot_reopen) {
            std::cerr << "[DaemonApp] Compact snapshot reopen refuses incompatible header storage" << std::endl;
            return false; // Never quarantine/reseed compact headers through legacy recovery.
        }
        std::string recovery_reason;
        if (schema_recovery_required) {
            recovery_reason = header_store->GetSchemaRecoveryReason();
        }
        if (has_legacy_entries) {
            if (!recovery_reason.empty()) {
                recovery_reason += "; ";
            }
            recovery_reason += "legacy-format headers detected";
        }

        std::cerr << "[DaemonApp] ⚠️ HeaderStore incompatible: " << recovery_reason
                  << ". Quarantining local header state and reseeding from the active chain."
                  << std::endl;

        const std::filesystem::path headers_path(datadir + "/headers");
        const std::filesystem::path backup_path =
            BuildHeaderStoreBackupPath(headers_path, recovery_reason);

        header_chain.reset();
        ctx_.header_chain.reset();

        header_store->Close();
        header_store.reset();
        ctx_.header_store.reset();

        std::string quarantine_detail;
        if (!QuarantineHeaderStoreDirectory(headers_path, backup_path, quarantine_detail)) {
            std::cerr << "[DaemonApp] ❌ Failed to quarantine header store: "
                      << quarantine_detail << std::endl;
            return false;
        }

        std::cerr << "[DaemonApp] ✅ HeaderStore quarantined at " << backup_path
                  << " (" << quarantine_detail << ")" << std::endl;

        header_store = std::make_shared<dinero::consensus::HeaderStore>(headers_path.string());
        if (!header_store->Open()) {
            std::cerr << "[DaemonApp] ❌ Failed to reopen clean header store" << std::endl;
            return false;
        }
        ctx_.header_store = header_store;

        header_chain = std::make_shared<dinero::consensus::HeaderChainSelector>(
            header_store.get(), failed_header_roots);
        ctx_.header_chain = header_chain;
        std::cout << "[DaemonApp] ✅ Clean HeaderStore reinitialized (" << headers_path
                  << ")" << std::endl;
    }

    if(compact_activation_reopen) {
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
        header_chain=OrchardSnapshotStore::CompletedActivationHeaders(*chain_db_,*header_store);
        ctx_.header_chain=header_chain;
#endif
    }
    // Phase N: Seed HeaderChainSelector with the full active header chain from ChainDB.
    // IMPORTANT: Do not rely on height index ordering here (it may be stale after prior forks).
    // We reconstruct by walking tip -> genesis via prev_block_hash, then replay genesis -> tip.
    // An AssumeUTXO-promoted datadir may have no pre-base ChainDB header rows even
    // though its separately persisted HeaderChainSelector contains the verified
    // chain. ResolveStartupHeader preserves the normal ChainDB-first behavior and
    // uses that selector only for genuine NotFound results.
    if (chain_db_ptr && !compact_snapshot_reopen) {
        auto tip_result = chain_db_ptr->getTip();
        if (tip_result.status() == Status::Ok) {
            const uint256 tip_hash = tip_result.value().hash;
            const uint32_t tip_height = static_cast<uint32_t>(tip_result.value().height);

            std::vector<uint256> chain_hashes;
            chain_hashes.reserve(static_cast<size_t>(tip_height) + 1);
            std::vector<BlockHeader> chain_headers;
            chain_headers.reserve(static_cast<size_t>(tip_height) + 1);

            uint256 current_hash = tip_hash;
            bool reached_genesis = false;
            uint64_t selector_fallbacks = 0;
            bool selector_preferred = false;

            // Fast restart path: the selector constructor already loaded its
            // durable store. Copy the entire tip branch under one lock; when it
            // is complete, there is nothing to seed or revalidate here because
            // AddHeader would only find the same existing hashes and return.
            std::vector<consensus::HeaderIndexEntry> selector_entries;
            uint256 unused_common_ancestor;
            const std::unordered_set<uint256> no_stop_hashes;
            const bool selector_already_complete =
                header_chain->CollectBranchCopiesByHash(
                    tip_hash, no_stop_hashes, selector_entries,
                    unused_common_ancestor) &&
                selector_entries.size() == static_cast<size_t>(tip_height) + 1 &&
                !selector_entries.empty() &&
                selector_entries.front().height == 0 &&
                selector_entries.back().height == tip_height;

            if (selector_already_complete) {
                for (const auto& entry : selector_entries) {
                    chain_hashes.push_back(entry.hash);
                    chain_headers.push_back(entry.header);
                }
                selector_fallbacks = selector_entries.size();
                reached_genesis = true;
            }

            auto resolve_seed_header = [&](const uint256& hash)
                -> StatusOr<daemon::StartupHeaderResolution> {
                // Snapshot promotion leaves a contiguous pre-base range absent
                // from ChainDB. After the first verified selector fallback,
                // avoid tens of thousands of guaranteed RocksDB misses. If the
                // selector unexpectedly lacks a later hash, fall back to the
                // normal ChainDB-first resolver rather than assuming absence.
                if (selector_preferred) {
                    consensus::HeaderIndexEntry entry;
                    if (header_chain->GetHeaderCopy(hash, entry) &&
                        entry.header.GetHash() == hash) {
                        ++selector_fallbacks;
                        return daemon::StartupHeaderResolution{
                            std::move(entry.header),
                            daemon::StartupHeaderSource::HeaderChainSelector};
                    }
                }
                auto resolved = daemon::ResolveStartupHeader(
                    *chain_db_ptr, header_chain.get(), hash);
                if (resolved.status() == Status::Ok &&
                    resolved.value().source == daemon::StartupHeaderSource::HeaderChainSelector) {
                    ++selector_fallbacks;
                    selector_preferred = true;
                }
                return resolved;
            };

            for (uint32_t steps = 0;
                 !selector_already_complete && steps <= tip_height + 1;
                 ++steps) {
                chain_hashes.push_back(current_hash);

                auto header_result = resolve_seed_header(current_hash);
                if (header_result.status() != Status::Ok) {
                    std::cerr << "[DaemonApp] ❌ HeaderChainSelector seed walk failed: missing header "
                              << current_hash.GetHex().substr(0, 16) << "..." << std::endl;
                    break;
                }

                const BlockHeader& header = header_result.value().header;
                chain_headers.push_back(header);
                if (header.prev_block_hash.IsNull()) {
                    reached_genesis = true;
                    break;
                }
                current_hash = header.prev_block_hash;
            }

            if (!reached_genesis) {
                std::cerr << "[DaemonApp] ❌ HeaderChainSelector seeding aborted: could not reach genesis from tip "
                          << tip_hash.GetHex().substr(0, 16) << "..." << std::endl;
            } else {
                if (!selector_already_complete) {
                    std::reverse(chain_hashes.begin(), chain_hashes.end());
                    std::reverse(chain_headers.begin(), chain_headers.end());
                }

                uint32_t headers_added = 0;
                bool replay_failed = false;
                if (selector_already_complete) {
                    headers_added = static_cast<uint32_t>(chain_headers.size());
                } else {
                    for (size_t i = 0; i < chain_headers.size(); ++i) {
                        if (!header_chain->AddHeader(chain_headers[i])) {
                            std::cerr << "[DaemonApp] ❌ HeaderChainSelector seed failed: parent-link rejection at "
                                      << chain_hashes[i].GetHex().substr(0, 16) << "..." << std::endl;
                            replay_failed = true;
                            break;
                        }
                        headers_added++;
                    }
                }

                // Recovery fallback:
                // If persisted selector state is corrupt/incomplete, clear and reseed
                // from active chain only. Normal path keeps persisted side branches.
                if (replay_failed) {
                    std::cerr << "[DaemonApp] ⚠️ HeaderChainSelector replay failed; "
                              << "recovering via clear + active-chain reseed." << std::endl;
                    header_chain->Clear();
                    headers_added = 0;

                    for (const auto& header : chain_headers) {
                        if (!header_chain->AddHeader(header)) {
                            break;
                        }
                        headers_added++;
                    }
                }

                std::cout << "[DaemonApp] ✅ Seeded HeaderChainSelector with " << headers_added
                          << "/" << chain_hashes.size()
                          << " headers from active tip walk (tip height " << tip_height
                          << ", selector fallbacks " << selector_fallbacks
                          << ", preserved persisted side branches when valid)" << std::endl;

                if (headers_added != chain_hashes.size()) {
                    std::cerr << "[DaemonApp] ⚠️ HeaderChainSelector seeding INCOMPLETE after tip walk; "
                              << "header sync may reject fork batches until repaired." << std::endl;
                }
            }
        }
    }

    // ═══════════════════════════════════════════════════════════════════════════
    // Startup audit: Fix stale height→hash index entries from pre-fix reorgs.
    // Walks the HEADER CHAIN backwards from the DB tip via prev_block_hash
    // (authoritative parent links) and corrects any height index entries
    // that don't match. This is independent of the in-memory block index
    // which may itself have been built from stale height→hash data.
    // ═══════════════════════════════════════════════════════════════════════════
    if (!compact_snapshot_reopen) {
        auto tip_result = chain_db_ptr->getTip();
        if (tip_result.status() == Status::Ok) {
            ChainWriteToken token;
            uint32_t fixed = 0;
            uint256 current_hash = tip_result.value().hash;
            int current_height = tip_result.value().height;

            while (current_height > 0) {
                auto existing = chain_db_ptr->getBlockHashByHeight(current_height);
                if (existing.status() == Status::Ok && existing.value() != current_hash) {
                    chain_db_ptr->putHeightIndex(token, current_height, current_hash);
                    fixed++;
                    std::cout << "[DaemonApp] Height index audit: height " << current_height
                              << " was " << existing.value().GetHex().substr(0, 16)
                              << "... now " << current_hash.GetHex().substr(0, 16) << "..." << std::endl;
                }
                // Walk backwards via the header's prev_block_hash (authoritative)
                auto header_result = chain_db_ptr->getHeader(current_hash);
                if (header_result.status() != Status::Ok) break;
                current_hash = header_result.value().prev_block_hash;
                current_height--;
            }
            if (fixed > 0) {
                std::cout << "[DaemonApp] ✅ Height index audit: fixed " << fixed
                          << " stale entries from previous reorgs" << std::endl;
            }
        }
    }

    // Release the temporary archival reader before bringing up the shared
    // runtime BlockStorage instance on the same datadir.
    startup_block_storage.reset();

    // Initialize HeaderSyncP2P (P2P protocol layer)
    auto header_sync = std::make_shared<dinero::consensus::HeaderSyncP2P>(header_chain.get());
    ctx_.header_sync = header_sync;
    std::cout << "[DaemonApp] ✅ HeaderSyncP2P initialized" << std::endl;

    // Initialize BlockStorage (flat file storage for downloaded blocks)
    auto block_storage = std::make_shared<dinero::BlockStorage>();
    auto storage_status = block_storage->init(std::filesystem::path(datadir));
    if (storage_status != Status::Ok) {
        std::cerr << "[DaemonApp] ⚠️ Failed to initialize BlockStorage: "
                 << StatusToString(storage_status) << std::endl;
        // Continue without block storage - headers sync will still work
    } else {
        ctx_.block_storage = block_storage;
        std::cout << "[DaemonApp] ✅ BlockStorage initialized (" << datadir << "/blocks)" << std::endl;
    }

    // Initialize BlockDownloadScheduler (block download orchestration)
    auto block_download = std::make_shared<dinero::consensus::BlockDownloadScheduler>(
        header_chain.get(),
        block_storage.get()
    );
    ctx_.block_download = block_download;

    // FIX 2 (issue #186): central block-download deferral for a pending
    // AssumeUTXO snapshot bootstrap. Tick() consults this predicate on EVERY
    // call site, so blocks never download from genesis while a snapshot is
    // pending (which would fill the UTXO and block the load). Resolves to false
    // once the snapshot loads or the bootstrap is abandoned (→ full IBD). No-op
    // for nodes without assumeutxo_snapshot (pending is never set).
    block_download->SetDeferCheck([this]() -> bool {
        if (!ctx_.chainstate) {
            return true;
        }
        // issue #751: the drain thread can start ticking before this
        // service's own Start() completes; every connect attempt in that
        // window returns TEMPORARY_FAIL ("service not started"), escalating
        // a false storage-wedge alarm after 50 ticks. Defer until started,
        // same mechanism already used for a pending snapshot bootstrap.
        if (!ctx_.chainstate->IsStarted()) {
            return true;
        }
        return ctx_.chainstate->IsSnapshotBootstrapPending();
    });

    // AssumeUTXO body backfill: EnableBackfill consults this predicate to
    // skip usable bodies already on disk. hasBlockByHash combines the ChainDB
    // flatfile-position/file-size metadata probe with the independently
    // synchronized unreadable-body quarantine, so a stale position cannot
    // suppress repair download. Lock-order contract (see
    // SetHasBlockBodyCallback doc): invoked under the scheduler mutex_; the
    // quarantine lock has no path back into the scheduler or chainstate.
    block_download->SetHasBlockBodyCallback(
        [this](const uint256& hash, uint32_t /*height*/) -> bool {
            return ctx_.chainstate && ctx_.chainstate->hasBlockByHash(hash);
        });
    block_download->SetGetBlockBodyPositionCallback(
        [this](const uint256& hash, uint32_t /*height*/)
            -> std::optional<FilePosition> {
            if (!ctx_.chainstate) {
                return std::nullopt;
            }
            return ctx_.chainstate->getStoredBlockPosition(hash);
        });

    // #309: persist a stored body's flatfile position to ChainDB metadata so a
    // not-yet-connected competing side-branch block is recognized by
    // HasArchivalBlockBody / the import loop (the scheduler has no ChainDB
    // handle of its own). Invoked OUTSIDE the scheduler mutex (see
    // SetPersistBodyPositionCallback doc), so taking chainstate/ChainDB locks
    // here is safe.
    block_download->SetPersistBodyPositionCallback(
        [this](const uint256& hash, const FilePosition& pos) {
            return ctx_.chainstate && ctx_.chainstate->PersistStoredBodyPosition(hash, pos);
        });

    // Seed the scheduler from the validated active chain tip, not the raw
    // ChainDB storage tip. ChainDB can be ahead during restart recovery when
    // blocks are stored on disk but chainstate has not replayed them yet.
    uint32_t scheduler_local_tip = 0;
    int stored_tip_height = -1;
    if (ctx_.chainstate) {
        if (auto* active_tip = ctx_.chainstate->GetActiveTip()) {
            scheduler_local_tip = static_cast<uint32_t>(active_tip->height);
        }
    }
    if (chain_db_ptr) {
        auto tip_result = chain_db_ptr->getTip();
        if (tip_result.status() == Status::Ok) {
            stored_tip_height = tip_result.value().height;
        }
    }
    block_download->SetLocalTipHeight(scheduler_local_tip);
    std::cout << "[DaemonApp] ✅ BlockDownloadScheduler initialized (active tip: "
              << scheduler_local_tip;
    if (stored_tip_height >= 0 && static_cast<uint32_t>(stored_tip_height) != scheduler_local_tip) {
        std::cout << ", stored tip: " << stored_tip_height;
    }
    std::cout << ")" << std::endl;

    // ═══════════════════════════════════════════════════════════════════════════
    // Phase G: Parallel Block Download Scheduler (10-20× IBD speedup)
    // ═══════════════════════════════════════════════════════════════════════════
    // Kill-switch: parallel_block_download config option (default: true)
    if (GetConfig().parallel_block_download) {
        std::cout << "[DaemonApp] Phase G: Initializing parallel block download..." << std::endl;

        // Create parallel scheduler with a live targeted-send callback. The
        // callback resolves P2PService at send time because P2PService is not
        // constructed yet at this point in daemon startup.
        auto parallel_download = std::make_shared<dinero::BlockDownloadScheduler>(
            [this](peer_id_t peer_id, const uint256& block_hash) -> bool {
                auto* ctx = DaemonContext::instance();
                if (!ctx || !ctx->p2p) {
                    g_logger.warning("[ParallelBlockDownloadScheduler] P2P service unavailable for GETDATA");
                    return false;
                }

                auto p2p_service = std::dynamic_pointer_cast<P2PService>(ctx->p2p);
                if (!p2p_service) {
                    g_logger.warning("[ParallelBlockDownloadScheduler] P2P service type mismatch");
                    return false;
                }

                const bool csn_mode = GetConfig().utreexo_stateless;
                const auto request_type=SelectBlockRequestInventory(block_hash,csn_mode);
                if (!request_type) return false;
                const uint32_t inv_type=static_cast<uint32_t>(*request_type);
                ::P2PMessage msg = ::P2PMessage::create_getdata_binary(
                    block_hash.begin(), 32, inv_type
                );
                const bool sent = p2p_service->get().send_to_peer(peer_id, msg);
                if (!sent) {
                    g_logger.warning("[ParallelBlockDownloadScheduler] Failed targeted GETDATA for block " +
                                     block_hash.GetHex().substr(0, 16) + "... to peer " + peer_id);
                }
                return sent;
            }
        );
        ctx_.parallel_block_download = parallel_download;
        std::cout << "[DaemonApp] ✅ ParallelBlockDownloadScheduler initialized (Phase G: 10-20× IBD speedup)" << std::endl;
    } else {
        std::cout << "[DaemonApp] ℹ️  Parallel block download DISABLED (config: parallel_block_download=false)" << std::endl;
    }

    // Phase G.2: Block propagation (minimal relay)
    auto block_relay = std::make_shared<BlockRelayManager>(
        ctx_.logger_interface,
        ctx_.parallel_block_download
    );
    ctx_.block_relay = block_relay;
    std::cout << "[DaemonApp] ✅ BlockRelayManager initialized (Phase G.2)" << std::endl;

    // Phase G.3: Mempool relay (minimal transaction propagation)
    auto tx_relay = std::make_shared<TxRelayManager>(ctx_.logger_interface);
    ctx_.tx_relay = tx_relay;
    std::cout << "[DaemonApp] ✅ TxRelayManager initialized (Phase G.3)" << std::endl;

    // Transaction orphan pool (holds TXs with missing parents for later resolution)
    auto tx_orphan_pool = std::make_unique<TxOrphanPool>();
    ctx_.orphan_pool = tx_orphan_pool.get();  // Non-owning pointer for RPC access
    tx_relay->SetOrphanPool(tx_orphan_pool.get());
    orphan_pool_owned_ = std::move(tx_orphan_pool);  // DaemonApp owns the lifetime
    std::cout << "[DaemonApp] ✅ TxOrphanPool initialized" << std::endl;

    // Phase 3: Network layer (depends on data layer)
    std::cout << "[DaemonApp] Phase 3: Network layer" << std::endl;

    auto p2p = std::make_shared<P2PService>();
    p2p->SetPhoneHistoryRoot(locked_datadir_guard_);
    ctx_.p2p = p2p;
    services_.push_back(p2p);

    // Phase 4: Application layer (depends on everything)
    std::cout << "[DaemonApp] Phase 4: Application layer" << std::endl;

    auto mining = std::make_shared<MiningService>();
    ctx_.mining = mining;
    services_.push_back(mining);

    auto metrics = std::make_shared<MetricsService>();
    ctx_.metrics = metrics;
    services_.push_back(metrics);

    // DIN <-> BTC swaps: Init() leaves it fully inert unless swap.enable=1.
    services_.push_back(std::make_shared<SwapService>());

    auto rpc = std::make_shared<RPCService>();
    ctx_.rpc = rpc;
    services_.push_back(rpc);


    // ⚡ Phase 7: Lightning Network (November 11, 2025)
    // ═════════════════════════════════════════════════════════════════════
    // Phase 3 COMPLETE: Lightning is now fully decoupled!
    // Lightning runs as a SEPARATE PROCESS (lightningd)
    // - dinerod = pure L1 node (blockchain, mempool, wallet)
    // - lightningd = optional L2 daemon (channels, HTLCs, routing)
    // - Communication via gRPC (WalletClient → dinerod gRPC server)
    // ═════════════════════════════════════════════════════════════════════
    std::cout << "[DaemonApp] ⚡ Lightning: DISABLED (use standalone 'lightningd' binary)" << std::endl;

    // Lightning auto-init DISABLED - run lightningd separately if needed
    // auto lightning = std::make_shared<dinero::lightning::LightningService>();
    // ctx_.lightning = lightning;
    // services_.push_back(lightning);

    // Phase 5: Optional services (feature extensions)
    std::cout << "[DaemonApp] Phase 5: Optional services (disabled for now)" << std::endl;

    // TODO: Re-enable optional services once they're needed
    // ctx_.event_bus = ... (EventBus)
    // ctx_.fiat_bridge = ... (FiatBridgeManager)
    // ctx_.marketplace = ... (MarketplaceManager)
    // ctx_.escrow = ... (EscrowManager)

    // Initialize logger interface for dependency injection BEFORE service Init()
    // ProductionLogger wraps the existing g_logger, enabling gradual migration
    ctx_.logger_interface = &dinero::ProductionLogger::instance();
    std::cout << "[DaemonApp] ✅ Logger interface initialized (dependency injection ready)" << std::endl;

    // Initialize all services
    for (auto& service : services_) {
        if (StopRequestedWhileStarting()) return false;
        std::cout << "[DaemonApp] Initializing " << service->Name() << "..." << std::endl;
        if (!service->Init(ctx_)) {
            if (StopRequestedWhileStarting()) return false;
            std::cerr << "[DaemonApp] ❌ Failed to initialize " << service->Name() << std::endl;
            return false;
        }
        std::cout << "[DaemonApp] ✅ " << service->Name() << " initialized" << std::endl;
    }
    if (compact_snapshot_reopen) initialize_pruning();

    // Phase 2: Create consensus engine after all services are initialized
    // Consensus engine needs ChainDB (from ChainstateService) and Mining (from MiningService)
    if (ctx_.chainstate && ctx_.mining) {
        auto chainstate = std::dynamic_pointer_cast<ChainstateService>(ctx_.chainstate);
        if (chainstate) {
            // Phase C: Create PoW consensus engine using BlockAssembler
            auto chain_db = chainstate->GetChainDB();
            if (chain_db && ctx_.block_assembler) {
                ctx_.consensus = CreatePowConsensusEngine(ctx_.block_assembler.get(), chain_db);
                std::cout << "[DaemonApp] ✅ Consensus engine created: " << ctx_.consensus->GetName() << std::endl;
            } else {
                if (!chain_db) {
                    std::cerr << "[DaemonApp] ⚠️ ChainDB not available, consensus engine not created" << std::endl;
                }
                if (!ctx_.block_assembler) {
                    std::cerr << "[DaemonApp] ⚠️ BlockAssembler not available, consensus engine not created" << std::endl;
                }
            }
        }
    }

    // Phase 39: ChainManager->SetMempool() call removed (ChainManager deleted)
    // Reorg reconciliation is now handled via service-to-service communication

    // Phase C.1 v2: Wire ChainstateService to P2PService for block broadcasting
    if (ctx_.chainstate && ctx_.p2p) {
        auto chainstate_service = std::dynamic_pointer_cast<ChainstateService>(ctx_.chainstate);
        auto p2p_service = std::dynamic_pointer_cast<P2PService>(ctx_.p2p);
        if (chainstate_service && p2p_service) {
            // Wire P2PService reference to Chainstate (for broadcasting)
            chainstate_service->setP2PService(p2p_service);
            std::cout << "[DaemonApp] ✅ ChainstateService wired to P2PService (block broadcasting enabled)" << std::endl;

            // Phase G.2: Wire BlockRelayManager to Chainstate (for announcements)
            if (ctx_.block_relay) {
                chainstate_service->setBlockRelayManager(ctx_.block_relay);
                std::cout << "[DaemonApp] ✅ ChainstateService wired to BlockRelayManager (Phase G.2 announcements)" << std::endl;
            }

            // P2P FIX: Wire HeaderChainSelector to Chainstate (for mined block tracking)
            // When blocks are connected via ConnectTip, their headers are added to HeaderChainSelector
            // This ensures header chain comparison works correctly during reorgs
            if (ctx_.header_chain) {
                chainstate_service->setHeaderChainSelector(ctx_.header_chain);
                std::cout << "[DaemonApp] ✅ ChainstateService wired to HeaderChainSelector (mined block tracking)" << std::endl;
            }

            // Explicitly disabled means no client construction or socket probe.
            // The optional legacy integration requires explicit opt-in. An
            // older config with no setting must use the Orchard-safe default.
            const auto oracle_config=std::dynamic_pointer_cast<ConfigService>(ctx_.config);
            const bool legacy_oracles_enabled=!oracle_config || oracle_config->GetBool("lightning.oracles.enable",false);
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
            if (Params().orchard_activation_height!=UINT32_MAX && legacy_oracles_enabled) {
                // A configured consumer remains configured even while disconnected.
                // No typed adapters exist for these legacy IPC clients. Refuse
                // before any socket probe, rather than declare failed clients absent.
                std::cerr << "[DaemonApp] Scheduled Orchard requires explicit disabled legacy oracles or typed adapters; refusing before IPC probe" << std::endl;
                return false;
            }
#endif
            if (legacy_oracles_enabled) {
            // Phase 9.2: Wire ChainOracleClient to Chainstate (for Lightning events)
            {
                auto chain_oracle = std::make_unique<dinero::ipc::ChainOracleClient>("/tmp/lightningd.sock");
                if (chain_oracle->connect()) {
                    chainstate_service->setChainOracleClient(std::move(chain_oracle));
                    std::cout << "[DaemonApp] ✅ ChainOracleClient wired (Phase 9.2: Lightning chain events enabled)" << std::endl;
                } else {
                    std::cout << "[DaemonApp] ℹ️  ChainOracleClient connection failed (lightningd not running?)" << std::endl;
                }
            }

            // Phase 9.2: Wire TimeOracleClient to Chainstate (for Lightning time tracking)
            {
                auto time_oracle = std::make_unique<dinero::ipc::TimeOracleClient>("/tmp/lightningd.sock");
                if (time_oracle->connect()) {
                    chainstate_service->setTimeOracleClient(std::move(time_oracle));
                    std::cout << "[DaemonApp] ✅ TimeOracleClient wired (Phase 9.2: Lightning time tracking enabled)" << std::endl;
                } else {
                    std::cout << "[DaemonApp] ℹ️  TimeOracleClient connection failed (lightningd not running?)" << std::endl;
                }
            }

            // Phase 9.2/9.3: Wire TransactionOracleClient to Chainstate (for Lightning TX tracking)
            // Phase 9.3: Now shared_ptr (shared with WatchRegistrationServer for bidirectional communication)
            {
                auto tx_oracle = std::make_shared<dinero::ipc::TransactionOracleClient>("/tmp/lightningd.sock");
                if (tx_oracle->connect()) {
                    chainstate_service->setTransactionOracleClient(tx_oracle);
                    std::cout << "[DaemonApp] ✅ TransactionOracleClient wired (Phase 9.2: Lightning TX tracking enabled)" << std::endl;

                    // Phase 9.3: Start watch registration server (bidirectional oracle communication)
                    // Allows lightningd to register transaction watches dynamically
                    watch_registration_server_ = std::make_unique<dinero::ipc::WatchRegistrationServer>(
                        "/tmp/dinerod.sock",
                        tx_oracle
                    );
                    if (watch_registration_server_->start()) {
                        std::cout << "[DaemonApp] ✅ WatchRegistrationServer started (Phase 9.3: Bidirectional oracle enabled)" << std::endl;
                    } else {
                        std::cout << "[DaemonApp] ⚠️  WatchRegistrationServer failed to start" << std::endl;
                        watch_registration_server_.reset();
                    }
                } else {
                    std::cout << "[DaemonApp] ℹ️  TransactionOracleClient connection failed (lightningd not running?)" << std::endl;
                }
            }

            }

            // Phase G.3: Wire TxRelayManager to Mempool (for announcements)
            auto mempool_service = std::dynamic_pointer_cast<MempoolService>(ctx_.mempool);
            if (ctx_.tx_relay && mempool_service) {
                mempool_service->setTxRelayManager(ctx_.tx_relay);
                std::cout << "[DaemonApp] ✅ MempoolService wired to TxRelayManager (Phase G.3 announcements)" << std::endl;
            }

            // Phase G.13: Wire BlockRelayManager to the canonical daemon mempool for
            // compact-block reconstruction against live transaction state.
            if (ctx_.block_relay && mempool_service) {
                std::weak_ptr<MempoolService> weak_pool = mempool_service;
                ctx_.block_relay->SetMempoolAccessFactory([weak_pool]() -> std::unique_ptr<MempoolAccess> {
                    return MempoolService::AcquirePoolUse(weak_pool.lock());
                });
                ctx_.block_relay->SetChainDB(chainstate_service->GetChainDB());
                std::cout << "[DaemonApp] ✅ BlockRelayManager wired to MempoolService (compact reconstruction)" << std::endl;
            }

            // Phase G.2/G.3: Wire P2P relay handlers (blocks and transactions)
            if (ctx_.block_relay || ctx_.tx_relay) {
                auto block_relay = ctx_.block_relay;
                auto tx_relay = ctx_.tx_relay;

                // Phase P.2: Create BridgeNode for serving utreexo blocks to stateless/mobile clients
                std::shared_ptr<network::BridgeNode> bridge_node;
                auto utreexo_forest = chainstate_service->utreexoForest();
                auto* consensus_utxo_set = chainstate_service->GetConsensusUTXOSet();
                if (utreexo_forest && consensus_utxo_set) {
                    // Use consensus UTXO set (ALL chain UTXOs) — NOT wallet index (wallet-only).
                    // IConsensusUTXOSet IS-A IUTXOProvider. Aliasing shared_ptr: non-owning,
                    // safe because ChainstateService outlives BridgeNode (shutdown order).
                    auto utxo_provider = std::shared_ptr<consensus::IUTXOProvider>(
                        std::shared_ptr<void>{}, static_cast<consensus::IUTXOProvider*>(consensus_utxo_set));
                    bridge_node = std::make_shared<network::BridgeNode>(
                        utxo_provider,
                        utreexo_forest,
                        nullptr,                           // No proof cache for now
                        chainstate_service->GetChainDB(),  // ChainDB for height lookups
                        ctx_.block_storage.get(),          // Flatfile-first block body reads
                        consensus_utxo_set                 // Forest lock owner (#578): proof
                                                           // serving reads take the shared lock
                    );
                    std::cout << "[DaemonApp] BridgeNode created with consensus UTXO set (Phase P.2)" << std::endl;

                    // Phase P.2: Wire BridgeNode to ChainstateService for proof pre-caching at connect time
                    // This ensures proofs are generated BEFORE the forest is updated
                    chainstate_service->setBridgeNode(bridge_node);
                    std::cout << "[DaemonApp] BridgeNode wired to ChainstateService (proof pre-caching enabled)" << std::endl;
                }

                // Phase 9.3: Best-effort proof gossip layer (invproof/getproof/proofdata).
                // This distributes recent proof availability and reduces repeated direct requests.
                std::shared_ptr<consensus::ProofGossipManager> proof_gossip;
                auto announced_proof_mutex = std::make_shared<std::mutex>();
                auto announced_proof_hashes = std::make_shared<std::unordered_set<uint256>>();
                auto announced_proof_order = std::make_shared<std::deque<uint256>>();
                if (bridge_node) {
                    proof_gossip = std::make_shared<consensus::ProofGossipManager>();
                    proof_gossip->SetProofProvider(
                        [bridge_node, chainstate_service](const uint256& block_hash)
                            -> std::optional<consensus::BlockUtreexoData> {
                            ChainDB* chain_db = chainstate_service ? chainstate_service->GetChainDB() : nullptr;
                            if (!chain_db) {
                                return std::nullopt;
                            }

                            GetUtreexoProofMessage request;
                            request.block_hashes.push_back(block_hash);
                            if (!request.isValid()) {
                                return std::nullopt;
                            }

                            auto block_provider = [chainstate_service](const uint256& requested_hash) -> std::optional<Block> {
                                auto block_result = chainstate_service->getBlockByHash(requested_hash);
                                if (block_result.status() != Status::Ok) {
                                    return std::nullopt;
                                }
                                return block_result.value();
                            };

                            auto proof_result = bridge_node->HandleProofRequest(request, block_provider);
                            if (proof_result.proofs.empty()) {
                                return std::nullopt;
                            }
                            return proof_result.proofs.front().proof_data;
                        });
                    chainstate_service->setProofGossipManager(proof_gossip);
                    std::cout << "[DaemonApp] ✅ Proof gossip manager initialized (Phase 9.3)" << std::endl;
                }

                // Phase P.3: Create StatelessNode for CSN block+proof validation
                std::shared_ptr<network::StatelessNode> stateless_node;
                if (GetConfig().utreexo_stateless && utreexo_forest) {
                    // Pass the forest OWNER (ConsensusUTXOSet), not a raw forest
                    // alias, so StatelessNode's writes/reads go through the
                    // guarded lock (CSN-mode forest read-during-free UAF fix).
                    stateless_node = std::make_shared<network::StatelessNode>(
                        chainstate_service->GetConsensusUTXOSet());

                    // Wire block provider (for fetching blocks by hash during sync loop)
                    // Capture chainstate_service (shared_ptr) to ensure ChainDB lifetime
                    stateless_node->setBlockProvider([chainstate_service](const uint256& hash) -> std::optional<Block> {
                        auto result = chainstate_service->getBlockByHash(hash);
                        if (result.status() != Status::Ok) return std::nullopt;
                        return result.value();
                    });

                    // Wire proof requester (fallback path when separate proof messages are used).
                    // Prefer bridge peers to reduce proof-starvation risk.
                    stateless_node->setProofRequester([p2p_service, proof_gossip](const std::vector<uint256>& block_hashes) {
                        if (block_hashes.empty()) {
                            return;
                        }

                        GetUtreexoProofMessage request;
                        request.block_hashes = block_hashes;
                        if (!request.isValid()) {
                            g_logger.warning("[CSN] Invalid proof request batch (size=" +
                                             std::to_string(block_hashes.size()) + ")");
                            return;
                        }

                        ::P2PMessage msg;
                        msg.command = MessageCommands::GETUTREEXOPROOFS;
                        msg.payload = request.serialize();
                        msg.checksum = 0;

                        auto peers = p2p_service->get().get_connected_peers();
                        std::vector<std::string> utreexo_peers;
                        utreexo_peers.reserve(peers.size());
                        int bridge_sent = 0;
                        for (const auto& peer : peers) {
                            const std::string peer_key = peer.to_string();
                            if (p2p_service->get().peer_has_service_flags(peer_key, ServiceFlags::NODE_UTREEXO)) {
                                utreexo_peers.push_back(peer_key);
                            }
                            if (!p2p_service->get().peer_has_service_flags(peer_key, ServiceFlags::NODE_UTREEXO_BRIDGE)) {
                                continue;
                            }
                            if (p2p_service->get().send_to_peer(peer_key, msg)) {
                                bridge_sent++;
                            }
                        }

                        if (bridge_sent == 0) {
                            g_logger.warning("[CSN] No bridge peers available for getutxoproofs; falling back to GETPROOF gossip path");
                            if (!proof_gossip) {
                                g_logger.warning("[CSN] GETPROOF fallback unavailable (proof_gossip disabled)");
                                return;
                            }
                            if (utreexo_peers.empty()) {
                                g_logger.warning("[CSN] No NODE_UTREEXO peers available for GETPROOF fallback");
                                return;
                            }

                            // Keep the round robin for a whole batch. Only the
                            // first slot is drawn by local verified-proof history.
                            std::vector<double> weights;
                            weights.reserve(utreexo_peers.size());
                            for (const auto& key : utreexo_peers) {
                                weights.push_back(p2p_service->get().proof_preference(key));
                            }
                            static thread_local std::mt19937 rng(std::random_device{}());
                            std::discrete_distribution<size_t> draw(weights.begin(), weights.end());
                            const size_t first = draw(rng);
                            size_t fallback_sent = 0;
                            for (size_t i = 0; i < block_hashes.size(); ++i) {
                                const auto req = proof_gossip->CreateProofRequest(block_hashes[i]);
                                ::P2PMessage fallback_msg;
                                fallback_msg.command = MessageCommands::GETPROOF;
                                fallback_msg.payload = req.Serialize();
                                fallback_msg.checksum = 0;

                                const std::string& peer_key = utreexo_peers[(first + i) % utreexo_peers.size()];
                                if (p2p_service->get().send_to_peer(peer_key, fallback_msg)) {
                                    fallback_sent++;
                                }
                            }

                            if (fallback_sent == 0) {
                                g_logger.warning("[CSN] GETPROOF fallback send failed for all blocks");
                            } else {
                                g_logger.info("[CSN] GETPROOF fallback sent for " + std::to_string(fallback_sent) +
                                              " block(s) across " + std::to_string(utreexo_peers.size()) + " peers");
                            }
                        }
                    });

                    // Wire peer ban callback
                    stateless_node->setPeerBanCallback([p2p_service](
                        const std::string& peer_id, const std::string& reason) {
                        g_logger.warning("[CSN] Banning peer " + peer_id + ": " + reason);
                        p2p_service->get().disconnect_peer(peer_id);
                    });

                    // Wire timeout disconnect callback (proof starvation mitigation).
                    stateless_node->setPeerDisconnectCallback([p2p_service](
                        const std::string& peer_id) {
                        g_logger.warning("[CSN] Disconnecting unresponsive proof peer " + peer_id);
                        p2p_service->get().disconnect_peer(peer_id);
                    });

                    // Wire StatelessNode to ChainstateService for CSN reorg support
                    chainstate_service->setStatelessNode(stateless_node);

                    std::cout << "[DaemonApp] ✅ StatelessNode created for CSN validation (Phase P.3)" << std::endl;
                }

                // OnInv: Handle block/tx announcements (Phase G.2 + G.3)
                // Note: CSN block requests now go through headers-first path (SetSendGetDataCallback)
                // which sends MSG_UTREEXO_BLOCK automatically when utreexo_stateless=true.
                // INV-based relay uses standard HandleInv for both full and CSN nodes.
                auto block_download_for_inv = ctx_.block_download;  // IBD check for inv suppression
                auto chainstate_for_inv = std::dynamic_pointer_cast<ChainstateService>(ctx_.chainstate);
                const bool csn_mode_for_inv = GetConfig().utreexo_stateless;
                p2p_service->OnInv = [block_relay, tx_relay, block_download_for_inv,
                                      chainstate_for_inv, p2p_service, csn_mode_for_inv](
                    const std::string& peer_addr, const ::P2PMessage& msg) {
                    g_logger.info("[Relay] OnInv received from " + peer_addr + " (payload size: " + std::to_string(msg.payload.size()) + ")");

                    // Parse inv message: count (1 byte) + [type (4 bytes) + hash (32 bytes)]*count
                    if (msg.payload.empty()) {
                        g_logger.warning("[Relay] Invalid inv message from " + peer_addr);
                        return;
                    }

                    uint8_t inv_count = msg.payload[0];
                    size_t expected_size = 1 + static_cast<size_t>(inv_count) * 36;
                    if (msg.payload.size() < expected_size) {
                        g_logger.warning("[Relay] Truncated inv message from " + peer_addr +
                                         " (count=" + std::to_string(inv_count) +
                                         ", size=" + std::to_string(msg.payload.size()) + ")");
                        return;
                    }

                    bool requested_headers_refresh = false;
                    auto request_headers_refresh = [&]() -> bool {
                        if (requested_headers_refresh || !chainstate_for_inv || !p2p_service) {
                            return false;
                        }
                        p2p_service->RequestHeadersRefreshForBlockAnnouncement(peer_addr);
                        requested_headers_refresh = true;
                        return true;
                    };

                    for (size_t i = 0; i < inv_count; ++i) {
                        size_t offset = 1 + i * 36;

                        // Extract inventory type (4 bytes LE)
                        uint32_t inv_type = 0;
                        std::memcpy(&inv_type, &msg.payload[offset], 4);

                        // Extract hash (32 bytes)
                        uint256 hash;
                        std::memcpy(hash.data, &msg.payload[offset + 4], 32);

                        g_logger.info("[Relay] Parsed inv[" + std::to_string(i) + "/" +
                                      std::to_string(inv_count) + "]: type=" +
                                      std::to_string(inv_type) + " hash=" +
                                      hash.GetHex().substr(0, 16) + "...");

                        // Route based on inventory type
                        if ((inv_type == 1 || inv_type == 0x50000001) && tx_relay) {
                            // MSG_TX = 1, MSG_UTREEXO_TX = 0x50000001
                            g_logger.info("[TX-RELAY] Received INV for tx " + hash.GetHex() +
                                         " (type=" + std::to_string(inv_type) + ")");
                            tx_relay->HandleInv(peer_addr, hash);
                        } else if (inv_type == 2 && block_relay) {
                            // MSG_BLOCK = 2
                            if (p2p_service) {
                                p2p_service->NoteBlockAnnouncement(peer_addr, hash);
                            }
                            if (csn_mode_for_inv) {
                                request_headers_refresh();

                                g_logger.info("[Relay] CSN mode routes block inv through headers-first sync, not BlockRelayManager (" +
                                              peer_addr + ")");
                                continue;
                            }
                            if (block_download_for_inv) {
                                request_headers_refresh();

                                if (!block_download_for_inv->HeadersSynced()) {
                                    g_logger.info("[Relay] Headers not yet synced; requesting headers instead of routing block inv from " +
                                                  peer_addr);
                                } else if (!block_download_for_inv->IsFullySynchronized()) {
                                    g_logger.info("[Relay] Block sync still catching up; requesting headers refresh instead of routing block inv from " +
                                                  peer_addr);
                                } else {
                                    g_logger.info("[Relay] Headers-first mode: requesting headers before block relay from " +
                                                  peer_addr);
                                }
                                continue;
                            }
                            g_logger.info("[Relay] Routing block inv to BlockRelayManager");
                            block_relay->HandleInv(peer_addr, hash);
                        } else {
                            g_logger.debug("[Relay] Unknown inventory type " + std::to_string(inv_type) + " from " + peer_addr);
                        }
                    }
                };

                // OnGetData: Handle block/tx requests (Phase G.2 + G.3 + P.2 + #4)
                struct UtreexoGetDataPeerBudget {
                    std::chrono::steady_clock::time_point window_start{};
                    uint32_t utreexo_block_requests{0};
                    uint32_t utreexo_tx_requests{0};
                    uint32_t total_utreexo_requests{0};
                    uint32_t consecutive_violations{0};
                };
                auto utreexo_getdata_budget_mutex = std::make_shared<std::mutex>();
                auto utreexo_getdata_budget =
                    std::make_shared<std::unordered_map<std::string, UtreexoGetDataPeerBudget>>();
                auto mempool_for_getdata = std::dynamic_pointer_cast<MempoolService>(ctx_.mempool);
                auto prune_for_getdata = ctx_.prune;
                p2p_service->OnGetData = [block_relay, tx_relay, bridge_node, chainstate_service, p2p_service,
                                          proof_gossip, announced_proof_mutex, announced_proof_hashes,
                                          announced_proof_order, mempool_for_getdata, prune_for_getdata,
                                          utreexo_getdata_budget_mutex,
                                          utreexo_getdata_budget](const std::string& peer_addr,
                                                                  const ::P2PMessage& msg) {
                    g_logger.info("[Relay] OnGetData received from " + peer_addr + " (payload size: " + std::to_string(msg.payload.size()) + ")");

                    // Parse getdata message: count (1 byte) + [type (4) + hash (32)] * count
                    if (msg.payload.empty()) {
                        g_logger.warning("[Relay] Invalid getdata message from " + peer_addr);
                        return;
                    }

                    uint8_t inv_count = msg.payload[0];
                    size_t expected_size = 1 + static_cast<size_t>(inv_count) * 36;
                    if (msg.payload.size() < expected_size) {
                        g_logger.warning("[Relay] Truncated getdata message from " + peer_addr +
                                         " (count=" + std::to_string(inv_count) +
                                         ", size=" + std::to_string(msg.payload.size()) + ")");
                        return;
                    }

                    // Route based on inventory type
                    // Standard Bitcoin types:
                    //   MSG_TX = 1, MSG_BLOCK = 2
                    // Utreexo extension types (BIP proposal):
                    //   MSG_UTREEXO_BLOCK = 0x50000002 (block + Utreexo proof)
                    constexpr uint32_t MSG_TX = static_cast<uint32_t>(dinero::InventoryType::MSG_TX);
                    constexpr uint32_t MSG_BLOCK = static_cast<uint32_t>(dinero::InventoryType::MSG_BLOCK);
                    constexpr uint32_t MSG_UTREEXO_BLOCK = static_cast<uint32_t>(dinero::InventoryType::MSG_UTREEXO_BLOCK);
                    constexpr uint32_t MSG_UTREEXO_TX = static_cast<uint32_t>(dinero::InventoryType::MSG_UTREEXO_TX);
                    constexpr uint32_t GETDATA_WINDOW_SECONDS = 10;
                    constexpr uint32_t MAX_UTREEXO_GETDATA_PER_WINDOW = 600;
                    constexpr uint32_t MAX_UTREEXO_BLOCK_GETDATA_PER_WINDOW = 500;  // Bulk sync needs headroom
                    constexpr uint32_t MAX_UTREEXO_TX_GETDATA_PER_WINDOW = 128;     // TX proofs stay strict
                    constexpr uint32_t MAX_UTREEXO_GETDATA_VIOLATIONS = 10;
                    constexpr uint32_t MAX_GETDATA_ITEMS = 200;

                    if (inv_count > MAX_GETDATA_ITEMS) {
                        g_logger.warning("[Relay] getdata request too large from " + peer_addr +
                                         " (count=" + std::to_string(inv_count) +
                                         ", max=" + std::to_string(MAX_GETDATA_ITEMS) + ")");
                        return;
                    }

                    auto consume_utreexo_getdata_budget = [&](uint32_t inv_type) -> bool {
                        bool over_budget = false;
                        uint32_t violations = 0;
                        {
                            std::lock_guard<std::mutex> lock(*utreexo_getdata_budget_mutex);
                            auto& budget = (*utreexo_getdata_budget)[peer_addr];
                            const auto now = std::chrono::steady_clock::now();
                            const bool window_expired =
                                budget.window_start.time_since_epoch().count() == 0 ||
                                now - budget.window_start >= std::chrono::seconds(GETDATA_WINDOW_SECONDS);

                            if (window_expired) {
                                budget.window_start = now;
                                budget.utreexo_block_requests = 0;
                                budget.utreexo_tx_requests = 0;
                                budget.total_utreexo_requests = 0;
                                budget.consecutive_violations = 0;
                            }

                            uint32_t* type_counter =
                                (inv_type == MSG_UTREEXO_BLOCK)
                                    ? &budget.utreexo_block_requests
                                    : &budget.utreexo_tx_requests;
                            const uint32_t type_limit =
                                (inv_type == MSG_UTREEXO_BLOCK)
                                    ? MAX_UTREEXO_BLOCK_GETDATA_PER_WINDOW
                                    : MAX_UTREEXO_TX_GETDATA_PER_WINDOW;

                            if (*type_counter + 1 > type_limit ||
                                budget.total_utreexo_requests + 1 > MAX_UTREEXO_GETDATA_PER_WINDOW) {
                                budget.consecutive_violations++;
                                violations = budget.consecutive_violations;
                                over_budget = true;
                            } else {
                                (*type_counter)++;
                                budget.total_utreexo_requests++;
                            }
                        }

                        if (over_budget) {
                            const std::string inv_name =
                                (inv_type == MSG_UTREEXO_BLOCK) ? "MSG_UTREEXO_BLOCK" : "MSG_UTREEXO_TX";
                            g_logger.warning("[Relay] getdata rate-limit exceeded for " + inv_name +
                                             " from " + peer_addr +
                                             " (violations=" + std::to_string(violations) + ")");
                            if (violations >= MAX_UTREEXO_GETDATA_VIOLATIONS) {
                                g_logger.warning("[Relay] Disconnecting peer for repeated getdata abuse: " + peer_addr);
                                p2p_service->get().disconnect_peer(peer_addr);
                            }
                            return false;
                        }

                        return true;
                    };

                    for (size_t i = 0; i < inv_count; ++i) {
                        size_t offset = 1 + i * 36;

                        // Extract inventory type and hash (same wire format as INV)
                        uint32_t inv_type = 0;
                        std::memcpy(&inv_type, &msg.payload[offset], 4);
                        uint256 hash;
                        std::memcpy(hash.data, &msg.payload[offset + 4], 32);

                        g_logger.info("[Relay] Parsed getdata[" + std::to_string(i) + "/" +
                                      std::to_string(inv_count) + "]: type=" +
                                      std::to_string(inv_type) + " hash=" +
                                      hash.GetHex().substr(0, 16) + "...");

                        if (inv_type == MSG_UTREEXO_BLOCK || inv_type == MSG_UTREEXO_TX) {
                            if (!consume_utreexo_getdata_budget(inv_type)) {
                                continue;
                            }
                        }

                    if (inv_type == MSG_TX && tx_relay) {
                        g_logger.info("[TX-RELAY] Received GETDATA for tx " + hash.GetHex());
                        tx_relay->HandleGetData(peer_addr, hash);
                    } else if (inv_type == MSG_UTREEXO_BLOCK) {
                        // ═══════════════════════════════════════════════════════════════
                        // Phase P.2: Serve Utreexo blocks to stateless/mobile clients
                        // ═══════════════════════════════════════════════════════════════
                        // CRITICAL: For MSG_UTREEXO_BLOCK requests, we MUST either:
                        //   1. Send UTXOBLK (block + proof)
                        //   2. Or send NOTFOUND
                        // We must NEVER fall back to sending a regular block, as this
                        // causes state divergence with Utreexo-enabled peers.
                        // ═══════════════════════════════════════════════════════════════
                        g_logger.info("[Relay] Received GETDATA for utreexo block " + hash.GetHex().substr(0, 16) + "...");

                        // Helper to send NOTFOUND for MSG_UTREEXO_BLOCK
                        auto sendUtreexoNotFound = [&]() {
                            std::vector<uint8_t> notfound_payload;
                            notfound_payload.push_back(0x01);  // count = 1
                            // Type = MSG_UTREEXO_BLOCK as uint32_t LE
                            notfound_payload.push_back(MSG_UTREEXO_BLOCK & 0xFF);
                            notfound_payload.push_back((MSG_UTREEXO_BLOCK >> 8) & 0xFF);
                            notfound_payload.push_back((MSG_UTREEXO_BLOCK >> 16) & 0xFF);
                            notfound_payload.push_back((MSG_UTREEXO_BLOCK >> 24) & 0xFF);
                            // Hash (32 bytes)
                            notfound_payload.insert(notfound_payload.end(), hash.begin(), hash.end());

                            ::P2PMessage notfound_msg;
                            notfound_msg.command = "notfound";
                            notfound_msg.payload = notfound_payload;
                            notfound_msg.checksum = 0;
                            p2p_service->get().send_to_peer(peer_addr, notfound_msg);
                            g_logger.info("[Relay] Sent NOTFOUND for utreexo block " + hash.GetHex().substr(0, 16) + "...");
                        };

                        if (!bridge_node) {
                            g_logger.warning("[Relay] No BridgeNode configured - sending NOTFOUND");
                            sendUtreexoNotFound();
                        } else {
                            // Retrieve block from ChainDB via ChainstateService
                            ChainDB* chain_db = chainstate_service ? chainstate_service->GetChainDB() : nullptr;
                            if (!chain_db) {
                                g_logger.error("[Relay] No ChainDB available - sending NOTFOUND");
                                sendUtreexoNotFound();
                            } else {
                                auto block_result = chainstate_service->getBlockByHash(hash);
                                if (block_result.status() != Status::Ok) {
                                    auto height_result = chain_db->getBlockHeight(hash);
                                    if (height_result.ok() && prune_for_getdata &&
                                        !prune_for_getdata->canServeBlock(static_cast<uint32_t>(height_result.value()))) {
                                        g_logger.warning("[Relay] Historical utreexo block pruned at height " +
                                                         std::to_string(height_result.value()) + ": " +
                                                         hash.GetHex().substr(0, 16) + "...");
                                    } else {
                                        g_logger.warning("[Relay] Block not found for utreexo getdata: " +
                                                         hash.GetHex().substr(0, 16) + "...");
                                    }
                                    sendUtreexoNotFound();
                                } else {
                                    const Block block = block_result.value();
                                    const bool block_has_spends = std::any_of(
                                        block.vtx.begin(),
                                        block.vtx.end(),
                                        [](const Transaction& tx) { return !tx.IsCoinbase(); });

                                    auto build_proof_message_from_stored_block =
                                        [&](UtreexoProofMessage& out_msg) -> bool {
                                            if (!block.utreexo.has_value()) {
                                                return false;
                                            }

                                            // For spend blocks, persisted proof data must be non-empty.
                                            // Coinbase-only blocks may carry an empty proof bundle.
                                            if (block_has_spends && block.utreexo->isEmpty()) {
                                                return false;
                                            }

                                            auto height_result = chain_db->getBlockHeight(hash);
                                            if (!height_result.ok()) {
                                                g_logger.warning("[Relay] Missing height index for stored-proof utreexo block " +
                                                                 hash.GetHex().substr(0, 16) + "...");
                                                return false;
                                            }

                                            out_msg.block_hash = hash;
                                            out_msg.block_height = static_cast<uint32_t>(height_result.value());
                                            out_msg.proof_data = *block.utreexo;
                                            out_msg.accumulator_root_after.assign(
                                                block.header.utreexo_root.data,
                                                block.header.utreexo_root.data + 32
                                            );

                                            consensus::UtreexoHash canonical_root_before;
                                            if (block.header.prev_block_hash.IsNull()) {
                                                canonical_root_before.assign(32, 0x00);
                                            } else {
                                                auto prev_result = chainstate_service->getBlockByHash(block.header.prev_block_hash);
                                                if (!prev_result.ok()) {
                                                    g_logger.warning("[Relay] Missing previous block for stored-proof utreexo block " +
                                                                     hash.GetHex().substr(0, 16) + "...");
                                                    return false;
                                                }
                                                const Block& prev_block = prev_result.value();
                                                canonical_root_before.assign(
                                                    prev_block.header.utreexo_root.data,
                                                    prev_block.header.utreexo_root.data + 32
                                                );
                                            }

                                            if (!out_msg.proof_data.accumulator_root_before.empty() &&
                                                out_msg.proof_data.accumulator_root_before != canonical_root_before) {
                                                g_logger.warning("[Relay] Rewriting stale persisted root_before metadata for block " +
                                                                 hash.GetHex().substr(0, 16) + "...");
                                            }
                                            out_msg.proof_data.accumulator_root_before = canonical_root_before;
                                            out_msg.accumulator_root_before = canonical_root_before;

                                            g_logger.info("[Relay] Serving persisted utreexo payload for block " +
                                                          hash.GetHex().substr(0, 16) + "...");
                                            return true;
                                        };

                                    // Route through bridge proof engine to leverage queueing,
                                    // request coalescing, and cache freshness checks.
                                    GetUtreexoProofMessage proof_req;
                                    proof_req.block_hashes.push_back(hash);
                                    auto proof_request_result = bridge_node->HandleProofRequest(
                                        proof_req,
                                        [chainstate_service](const uint256& requested_hash) -> std::optional<Block> {
                                            auto requested_block = chainstate_service->getBlockByHash(requested_hash);
                                            if (requested_block.status() != Status::Ok) {
                                                return std::nullopt;
                                            }
                                            return requested_block.value();
                                        });

                                    std::optional<consensus::UtreexoTransitionProof> transition_proof;
                                    auto load_transition_proof = [&]() -> bool {
                                        auto tp_opt = bridge_node->GetTransitionProof(hash);
                                        if (!tp_opt && chain_db) {
                                            auto height_result = chain_db->getBlockHeight(hash);
                                            if (height_result.ok()) {
                                                auto tp_db = chain_db->getTransitionProof(static_cast<int>(height_result.value()));
                                                if (tp_db.status() == Status::Ok) {
                                                    try {
                                                        tp_opt = consensus::UtreexoTransitionProof::deserialize(tp_db.value());
                                                    } catch (...) {
                                                        tp_opt.reset();
                                                    }
                                                }
                                            }
                                        }
                                        if (tp_opt && !tp_opt->isEmpty()) {
                                            transition_proof = std::move(tp_opt);
                                            return true;
                                        }
                                        return false;
                                    };

                                    UtreexoProofMessage proof_msg;
                                    bool served_transition_only = false;
                                    if (build_proof_message_from_stored_block(proof_msg)) {
                                        // Prefer persisted proof payloads when available. They
                                        // avoid historical regeneration entirely and exactly match
                                        // the proof that originally validated this block.
                                    } else if (!proof_request_result.proofs.empty()) {
                                        proof_msg = proof_request_result.proofs.front();
                                        g_logger.info("[Relay] Serving bridge-generated utreexo proof for block " +
                                                      hash.GetHex().substr(0, 16) + "...");
                                    } else if (load_transition_proof()) {
                                        auto height_result = chain_db->getBlockHeight(hash);
                                        if (!height_result.ok()) {
                                            g_logger.warning("[Relay] Missing height index for TP-only utreexo block " +
                                                             hash.GetHex().substr(0, 16) + "...");
                                            sendUtreexoNotFound();
                                            continue;
                                        }

                                        proof_msg.block_hash = hash;
                                        proof_msg.block_height = static_cast<uint32_t>(height_result.value());
                                        proof_msg.accumulator_root_after.assign(
                                            block.header.utreexo_root.data,
                                            block.header.utreexo_root.data + 32
                                        );
                                        proof_msg.proof_data = consensus::BlockUtreexoData();
                                        served_transition_only = true;
                                        g_logger.info("[Relay] Serving TP-only historical utreexo block " +
                                                      hash.GetHex().substr(0, 16) + "...");
                                    } else {
                                        g_logger.warning("[Relay] Bridge proof engine returned no proof for " +
                                                         hash.GetHex().substr(0, 16) + "...");
                                        sendUtreexoNotFound();
                                        continue;
                                    }

                                    const uint32_t block_height = proof_msg.block_height;
                                    const auto& proof_data = proof_msg.proof_data;

                                    // Serialize utxoblk v3 message:
                                    // [1 byte]   version = 0x03
                                    // [32 bytes] block_hash
                                    // [4 bytes]  block_height (uint32 LE)
                                    // [32 bytes] accumulator_root_after
                                    // [4 bytes]  block_size (uint32 LE)
                                    // [N bytes]  block_data
                                    // [4 bytes]  proof_size (uint32 LE)
                                    // [M bytes]  proof_data
                                    // [4 bytes]  tp_size (uint32 LE)   ← v3
                                    // [T bytes]  transition_proof      ← v3
                                    std::string block_serialized = block.Serialize();
                                    uint32_t block_size = static_cast<uint32_t>(block_serialized.size());
                                    // TP-only historical fallback intentionally carries no batch
                                    // proof payload. Older bridges encoded an "empty" batch proof
                                    // as 32 zero root bytes + zero deletions, which the CSN
                                    // could misclassify as batch mode and reject at root_before.
                                    std::vector<uint8_t> proof_serialized =
                                        served_transition_only ? std::vector<uint8_t>() : proof_data.serialize();
                                    uint32_t proof_size = static_cast<uint32_t>(proof_serialized.size());

                                    std::vector<uint8_t> payload;
                                    payload.reserve(1 + 32 + 4 + 32 + 4 + block_size + 4 + proof_size + 4 + 512 * 1024);

                                    // Version (1 byte)
                                    payload.push_back(0x03);

                                    // Block hash (32 bytes)
                                    payload.insert(payload.end(), hash.begin(), hash.end());

                                    // Block height (4 bytes LE)
                                    payload.push_back(block_height & 0xFF);
                                    payload.push_back((block_height >> 8) & 0xFF);
                                    payload.push_back((block_height >> 16) & 0xFF);
                                    payload.push_back((block_height >> 24) & 0xFF);

                                    // Accumulator root after (32 bytes)
                                    payload.insert(payload.end(),
                                                   proof_msg.accumulator_root_after.begin(),
                                                   proof_msg.accumulator_root_after.end());

                                    // Block size (4 bytes LE)
                                    payload.push_back(block_size & 0xFF);
                                    payload.push_back((block_size >> 8) & 0xFF);
                                    payload.push_back((block_size >> 16) & 0xFF);
                                    payload.push_back((block_size >> 24) & 0xFF);

                                    // Block data
                                    payload.insert(payload.end(), block_serialized.begin(), block_serialized.end());

                                    // Proof size (4 bytes LE)
                                    payload.push_back(proof_size & 0xFF);
                                    payload.push_back((proof_size >> 8) & 0xFF);
                                    payload.push_back((proof_size >> 16) & 0xFF);
                                    payload.push_back((proof_size >> 24) & 0xFF);

                                    // Proof data
                                    payload.insert(payload.end(), proof_serialized.begin(), proof_serialized.end());

                                    // v3: Append transition proof
                                    {
                                        std::vector<uint8_t> tp_bytes;
                                        // Try cache first, then ChainDB
                                        if (!transition_proof.has_value()) {
                                            load_transition_proof();
                                        }
                                        if (transition_proof.has_value()) {
                                            tp_bytes = transition_proof->serialize();
                                        }
                                        uint32_t tp_size = static_cast<uint32_t>(tp_bytes.size());
                                        payload.push_back(tp_size & 0xFF);
                                        payload.push_back((tp_size >> 8) & 0xFF);
                                        payload.push_back((tp_size >> 16) & 0xFF);
                                        payload.push_back((tp_size >> 24) & 0xFF);
                                        if (tp_size > 0) {
                                            payload.insert(payload.end(), tp_bytes.begin(), tp_bytes.end());
                                        }
                                    }

                                    // Send utxoblk message
                                    ::P2PMessage utxoblk_msg;
                                    utxoblk_msg.command = "utxoblk";
                                    utxoblk_msg.payload = payload;
                                    utxoblk_msg.checksum = 0;  // P2PManager will calculate
                                    const bool utxoblk_sent =
                                        p2p_service->get().send_to_peer(peer_addr, utxoblk_msg);
                                    if (!utxoblk_sent) {
                                        g_logger.warning("[Relay] FAILED to send utreexo block " +
                                                         hash.GetHex().substr(0, 16) + "... to " + peer_addr +
                                                         " (send_to_peer returned false)");
                                    }

                                    // Phase 9.3: Announce recent proof availability (best effort).
                                    if (proof_gossip && !proof_data.isEmpty()) {
                                        bool should_announce = false;
                                        {
                                            std::lock_guard<std::mutex> lock(*announced_proof_mutex);
                                            if (announced_proof_hashes->insert(hash).second) {
                                                announced_proof_order->push_back(hash);
                                                should_announce = true;

                                                constexpr size_t MAX_ANNOUNCED_PROOF_INV = 2048;
                                                while (announced_proof_order->size() > MAX_ANNOUNCED_PROOF_INV) {
                                                    const uint256 evicted = announced_proof_order->front();
                                                    announced_proof_order->pop_front();
                                                    announced_proof_hashes->erase(evicted);
                                                }
                                            }
                                        }

                                        if (should_announce) {
                                            const auto inv = proof_gossip->AnnounceProof(hash, proof_data);
                                            ::P2PMessage inv_msg;
                                            inv_msg.command = MessageCommands::INVPROOF;
                                            inv_msg.payload = inv.Serialize();
                                            inv_msg.checksum = 0;
                                            p2p_service->get().broadcast_message_async(inv_msg);
                                        }
                                    }

                                    // Diagnostic: log roots being sent for debugging
                                    {
                                        auto& rb = proof_data.accumulator_root_before;
                                        std::string rb_hex, ra_hex;
                                        for (size_t i = 0; i < std::min(rb.size(), static_cast<size_t>(8)); i++) {
                                            char buf[3];
                                            snprintf(buf, sizeof(buf), "%02x", rb[i]);
                                            rb_hex += buf;
                                        }
                                        for (size_t i = 0; i < std::min(proof_msg.accumulator_root_after.size(),
                                                                        static_cast<size_t>(8)); i++) {
                                            char buf[3];
                                            snprintf(buf, sizeof(buf), "%02x", proof_msg.accumulator_root_after[i]);
                                            ra_hex += buf;
                                        }
                                        g_logger.info("[Relay] utxoblk height=" + std::to_string(block_height) +
                                                      " root_before=" + rb_hex + "..." +
                                                      " root_after=" + ra_hex + "..." +
                                                      " dels=" + std::to_string(proof_data.spend_proof.targets.size()) +
                                                      " spent_outs=" + std::to_string(proof_data.spent_outputs.size()));
                                    }
                                    if (utxoblk_sent) {
                                        g_logger.info("[Relay] Sent utreexo block " + hash.GetHex().substr(0, 16) +
                                                      "... to " + peer_addr +
                                                      " (block=" + std::to_string(block_size) +
                                                      " proof=" + std::to_string(proof_size) + " bytes)");
                                    }
                                }
                            }
                        }
                    } else if (inv_type == MSG_UTREEXO_TX && mempool_for_getdata) {
                        // ═══════════════════════════════════════════════════════════════
                        // Phase #4: Serve Utreexo tx to CSN peers (tx + per-input proofs)
                        // Bridge nodes generate fresh proofs; CSNs serve cached payloads
                        // ═══════════════════════════════════════════════════════════════
                        g_logger.info("[TX-RELAY] Received GETDATA for utreexo tx " + hash.GetHex().substr(0, 16) + "...");

                        // Helper: send notfound for MSG_UTREEXO_TX
                        auto sendUtreexoTxNotFound = [&]() {
                            std::vector<uint8_t> notfound_payload;
                            notfound_payload.push_back(0x01);
                            notfound_payload.push_back(MSG_UTREEXO_TX & 0xFF);
                            notfound_payload.push_back((MSG_UTREEXO_TX >> 8) & 0xFF);
                            notfound_payload.push_back((MSG_UTREEXO_TX >> 16) & 0xFF);
                            notfound_payload.push_back((MSG_UTREEXO_TX >> 24) & 0xFF);
                            notfound_payload.insert(notfound_payload.end(), hash.begin(), hash.end());
                            ::P2PMessage nf_msg;
                            nf_msg.command = "notfound";
                            nf_msg.payload = notfound_payload;
                            nf_msg.checksum = 0;
                            p2p_service->get().send_to_peer(peer_addr, nf_msg);
                        };

                        if (bridge_node) {
                            std::unique_ptr<MempoolService::PoolUse> pool_use;
                            std::optional<std::vector<uint8_t>> payload;
                            {
                                auto selected = chainstate_service->AcquireBlockIngressActivationLock();
                                pool_use = MempoolService::AcquirePoolUse(mempool_for_getdata);
                                const auto entry = pool_use->Pool().getMempoolEntry(hash);
                                if (entry && entry->tx.HasBody() && entry->tx.GetTxid().AsUint256() == hash)
                                    payload = CaptureUtreexoTransactionPayload(entry->tx,*bridge_node);
                            }
                            if (!payload) {
                                sendUtreexoTxNotFound();
                            } else {
                                ::P2PMessage utxotx_msg;
                                utxotx_msg.command = "utxotx";
                                utxotx_msg.payload = std::move(*payload);
                                utxotx_msg.checksum = 0;
                                p2p_service->get().send_to_peer(peer_addr,utxotx_msg);
                            }
                        } else {
                            // CSN PATH: Serve cached utxotx payload from mempool
                            auto pool_use = MempoolService::AcquirePoolUse(mempool_for_getdata);
                            auto cached = pool_use->Pool().getCachedUtxoTxPayload(hash);
                            if (!cached.has_value()) {
                                g_logger.debug("[TX-RELAY] No cached utxotx for " + hash.GetHex().substr(0, 16) +
                                              " (not found or stale)");
                                sendUtreexoTxNotFound();
                            } else {
                                ::P2PMessage utxotx_msg;
                                utxotx_msg.command = "utxotx";
                                utxotx_msg.payload = std::move(*cached);
                                utxotx_msg.checksum = 0;
                                p2p_service->get().send_to_peer(peer_addr, utxotx_msg);
                                g_logger.info("[TX-RELAY] Served cached utxotx " + hash.GetHex().substr(0, 16) +
                                             "... to " + peer_addr);
                            }
                        }
                    } else if (inv_type == MSG_BLOCK && block_relay) {
                        // Regular block request
                        g_logger.info("[Relay] Routing block getdata to BlockRelayManager");
                        block_relay->HandleGetData(peer_addr, hash);
                    } else {
                        g_logger.debug("[Relay] Unknown getdata type " + std::to_string(inv_type) + " from " + peer_addr);
                    }
                    }
                };

                std::cout << "[DaemonApp] ✅ Phase G.2/G.3 relay handlers wired (OnInv, OnGetData)" << std::endl;

                // Phase 7.4: Wire proof-serving commands into active P2PService path.
                // This keeps bridge-node proof serving on the active P2P service path.
                struct ProofServingPeerBudget {
                    std::chrono::steady_clock::time_point window_start{};
                    uint32_t proof_requests{0};
                    uint32_t proof_hashes{0};
                    uint32_t header_requests{0};
                    uint32_t locator_hashes{0};
                    uint32_t consecutive_violations{0};
                };
                auto proof_serving_budget_mutex = std::make_shared<std::mutex>();
                auto proof_serving_budget = std::make_shared<std::unordered_map<std::string, ProofServingPeerBudget>>();

                // Gossip proof serving (getproof/proofdata) has separate pressure patterns from
                // getutxoproof/getutxohdrs, so it gets its own per-peer budget.
                struct ProofGossipPeerBudget {
                    std::chrono::steady_clock::time_point window_start{};
                    uint32_t getproof_requests{0};
                    uint32_t proofdata_messages{0};
                    uint64_t proofdata_bytes{0};
                    uint32_t consecutive_violations{0};
                };
                auto proof_gossip_budget_mutex = std::make_shared<std::mutex>();
                auto proof_gossip_budget = std::make_shared<std::unordered_map<std::string, ProofGossipPeerBudget>>();

                // Phase 9.3: Proof gossip protocol handlers (best-effort proof availability).
                auto peer_id_from_addr = [](const std::string& addr) -> uint64_t {
                    return static_cast<uint64_t>(std::hash<std::string>{}(addr));
                };

                p2p_service->OnInvProof = [proof_gossip, p2p_service, stateless_node, chainstate_service, peer_id_from_addr](
                    const std::string& peer_addr,
                    const ::P2PMessage& msg
                ) {
                    if (!proof_gossip) {
                        return;
                    }
                    if (!stateless_node) {
                        // Full nodes don't need to chase gossip proofs.
                        return;
                    }
                    if (msg.payload.size() < 69 || msg.payload.size() > 512) {
                        g_logger.warning("[ProofGossip] Invalid invproof payload size from " + peer_addr +
                                         ": " + std::to_string(msg.payload.size()));
                        return;
                    }

                    const auto inv = consensus::InvProof::Deserialize(msg.payload);
                    if (inv.block_hash.IsNull()) {
                        g_logger.warning("[ProofGossip] invproof missing block hash from " + peer_addr);
                        return;
                    }

                    if (!proof_gossip->HandleInvProof(inv, peer_id_from_addr(peer_addr))) {
                        return;
                    }

                    // Only consume best-effort proof gossip once the CSN is fully synced.
                    // During headers/proofs/blocks sync, proofs already arrive on the primary
                    // utxoblk / scheduled proof paths, and gossip traffic for historical blocks
                    // turns into redundant late responses that can destabilize churn/restart runs.
                    if (stateless_node->GetSyncState() != network::StatelessSyncState::SYNCED) {
                        g_logger.debug("[ProofGossip] Ignoring invproof while CSN sync_state=" +
                                       std::to_string(static_cast<int>(stateless_node->GetSyncState())) +
                                       " for block " + inv.block_hash.GetHex().substr(0, 16) + "...");
                        return;
                    }

                    const auto req = proof_gossip->CreateProofRequest(inv.block_hash);
                    ::P2PMessage request;
                    request.command = MessageCommands::GETPROOF;
                    request.payload = req.Serialize();
                    request.checksum = 0;
                    if (!p2p_service->get().send_to_peer(peer_addr, request)) {
                        g_logger.warning("[ProofGossip] Failed sending getproof to " + peer_addr);
                    } else {
                        stateless_node->TrackExternalProofRequest(inv.block_hash);
                        g_logger.info("[ProofGossip] Requested gossiped proof for block " +
                                      inv.block_hash.GetHex().substr(0, 16) + "... from " + peer_addr);
                    }
                };

                p2p_service->OnGetProof = [proof_gossip, p2p_service, peer_id_from_addr,
                                           proof_gossip_budget_mutex, proof_gossip_budget](
                    const std::string& peer_addr,
                    const ::P2PMessage& msg
                ) {
                    constexpr uint32_t GETPROOF_WINDOW_SECONDS = 5;
                    constexpr uint32_t MAX_GETPROOF_REQ_PER_WINDOW = 24;
                    constexpr uint32_t MAX_GETPROOF_VIOLATIONS = 4;

                    if (!proof_gossip) {
                        return;
                    }
                    if (!p2p_service->get().peer_has_service_flags(peer_addr, ServiceFlags::NODE_UTREEXO)) {
                        g_logger.warning("[ProofGossip] getproof rejected from non-utreexo peer " + peer_addr);
                        return;
                    }

                    bool over_budget = false;
                    uint32_t violations = 0;
                    {
                        std::lock_guard<std::mutex> lock(*proof_gossip_budget_mutex);
                        auto& budget = (*proof_gossip_budget)[peer_addr];
                        const auto now = std::chrono::steady_clock::now();
                        const bool window_expired =
                            budget.window_start.time_since_epoch().count() == 0 ||
                            now - budget.window_start >= std::chrono::seconds(GETPROOF_WINDOW_SECONDS);

                        if (window_expired) {
                            budget.window_start = now;
                            budget.getproof_requests = 0;
                            budget.proofdata_messages = 0;
                            budget.proofdata_bytes = 0;
                            budget.consecutive_violations = 0;
                        }

                        if (budget.getproof_requests + 1 > MAX_GETPROOF_REQ_PER_WINDOW) {
                            budget.consecutive_violations++;
                            violations = budget.consecutive_violations;
                            over_budget = true;
                        } else {
                            budget.getproof_requests++;
                        }
                    }

                    if (over_budget) {
                        proof_gossip->RecordGetProofRateLimited();
                        g_logger.warning("[ProofGossip] getproof rate-limit exceeded from " + peer_addr +
                                         " (violations=" + std::to_string(violations) + ")");
                        if (violations >= MAX_GETPROOF_VIOLATIONS) {
                            proof_gossip->RecordPeerDisconnectedForAbuse();
                            g_logger.warning("[ProofGossip] Disconnecting peer for repeated getproof abuse: " + peer_addr);
                            p2p_service->get().disconnect_peer(peer_addr);
                        }
                        return;
                    }

                    if (msg.payload.size() != 64) {
                        proof_gossip->RecordInvalidGetProofPayload();
                        g_logger.warning("[ProofGossip] Invalid getproof payload size from " + peer_addr +
                                         ": " + std::to_string(msg.payload.size()));
                        return;
                    }

                    const auto req = consensus::GetProof::Deserialize(msg.payload);
                    if (req.block_hash.IsNull()) {
                        proof_gossip->RecordInvalidGetProofPayload();
                        g_logger.warning("[ProofGossip] getproof missing block hash from " + peer_addr);
                        return;
                    }
                    auto resp = proof_gossip->HandleProofRequest(req, peer_id_from_addr(peer_addr));
                    if (!resp.has_value()) {
                        return;
                    }

                    ::P2PMessage response;
                    response.command = MessageCommands::PROOFDATA;
                    response.payload = resp->Serialize();
                    response.checksum = 0;
                    if (!p2p_service->get().send_to_peer(peer_addr, response)) {
                        g_logger.warning("[ProofGossip] Failed sending proofdata to " + peer_addr);
                    }
                };

                p2p_service->OnProofData = [proof_gossip, stateless_node, chainstate_service, p2p_service,
                                            peer_id_from_addr, proof_gossip_budget_mutex, proof_gossip_budget](
                    const std::string& peer_addr,
                    const ::P2PMessage& msg
                ) {
                    constexpr uint32_t PROOFDATA_WINDOW_SECONDS = 5;
                    constexpr uint32_t MAX_PROOFDATA_MSG_PER_WINDOW = 64;
                    constexpr uint64_t MAX_PROOFDATA_BYTES_PER_WINDOW = 4ULL * 1024ULL * 1024ULL;
                    constexpr uint32_t MAX_PROOFDATA_VIOLATIONS = 4;

                    if (!proof_gossip) {
                        return;
                    }
                    if (!p2p_service->get().peer_has_service_flags(peer_addr, ServiceFlags::NODE_UTREEXO)) {
                        g_logger.warning("[ProofGossip] proofdata rejected from non-utreexo peer " + peer_addr);
                        return;
                    }

                    bool over_budget = false;
                    uint32_t violations = 0;
                    {
                        std::lock_guard<std::mutex> lock(*proof_gossip_budget_mutex);
                        auto& budget = (*proof_gossip_budget)[peer_addr];
                        const auto now = std::chrono::steady_clock::now();
                        const bool window_expired =
                            budget.window_start.time_since_epoch().count() == 0 ||
                            now - budget.window_start >= std::chrono::seconds(PROOFDATA_WINDOW_SECONDS);

                        if (window_expired) {
                            budget.window_start = now;
                            budget.getproof_requests = 0;
                            budget.proofdata_messages = 0;
                            budget.proofdata_bytes = 0;
                            budget.consecutive_violations = 0;
                        }

                        if (budget.proofdata_messages + 1 > MAX_PROOFDATA_MSG_PER_WINDOW ||
                            budget.proofdata_bytes + msg.payload.size() > MAX_PROOFDATA_BYTES_PER_WINDOW) {
                            budget.consecutive_violations++;
                            violations = budget.consecutive_violations;
                            over_budget = true;
                        } else {
                            budget.proofdata_messages++;
                            budget.proofdata_bytes += msg.payload.size();
                        }
                    }

                    if (over_budget) {
                        proof_gossip->RecordProofDataRateLimited();
                        g_logger.warning("[ProofGossip] proofdata rate-limit exceeded from " + peer_addr +
                                         " (violations=" + std::to_string(violations) + ")");
                        if (violations >= MAX_PROOFDATA_VIOLATIONS) {
                            proof_gossip->RecordPeerDisconnectedForAbuse();
                            g_logger.warning("[ProofGossip] Disconnecting peer for repeated proofdata abuse: " + peer_addr);
                            p2p_service->get().disconnect_peer(peer_addr);
                        }
                        return;
                    }

                    // 32-byte block hash + serialized BlockUtreexoData payload.
                    if (msg.payload.size() < 33 || msg.payload.size() > 12 * 1024 * 1024) {
                        proof_gossip->RecordInvalidProofDataPayload();
                        g_logger.warning("[ProofGossip] Invalid proofdata payload size from " + peer_addr +
                                         ": " + std::to_string(msg.payload.size()));
                        return;
                    }

                    consensus::ProofData data;
                    try {
                        data = consensus::ProofData::Deserialize(msg.payload);
                    } catch (const std::exception& e) {
                        proof_gossip->RecordInvalidProofDataPayload();
                        g_logger.warning("[ProofGossip] Failed to deserialize proofdata from " + peer_addr +
                                         ": " + std::string(e.what()));
                        return;
                    } catch (...) {
                        proof_gossip->RecordInvalidProofDataPayload();
                        g_logger.warning("[ProofGossip] Failed to deserialize proofdata from " + peer_addr);
                        return;
                    }
                    if (data.block_hash.IsNull()) {
                        proof_gossip->RecordInvalidProofDataPayload();
                        g_logger.warning("[ProofGossip] proofdata missing block hash from " + peer_addr);
                        return;
                    }

                    if (!proof_gossip->HandleProofData(data, peer_id_from_addr(peer_addr))) {
                        g_logger.debug("[ProofGossip] Unsolicited proofdata from " + peer_addr +
                                       " block=" + data.block_hash.GetHex().substr(0, 16) + "...");
                        return;
                    }

                    if (!stateless_node || !chainstate_service) {
                        // Full/stateful nodes still meter and track proofdata abuse via
                        // ProofGossipManager stats, but only CSN nodes consume proof payloads.
                        g_logger.debug("[ProofGossip] Expected proofdata received on non-CSN node; ignoring consume path");
                        return;
                    }

                    ChainDB* chain_db = chainstate_service->GetChainDB();
                    if (!chain_db) {
                        g_logger.warning("[ProofGossip] ChainDB unavailable while processing proofdata for block " +
                                         data.block_hash.GetHex().substr(0, 16) + "...");
                        return;
                    }

                    auto block_result = chainstate_service->getBlockByHash(data.block_hash);
                    if (!block_result.ok()) {
                        g_logger.warning("[ProofGossip] Missing block for proofdata " +
                                         data.block_hash.GetHex().substr(0, 16) + "...");
                        return;
                    }

                    auto height_result = chain_db->getBlockHeight(data.block_hash);
                    if (!height_result.ok()) {
                        g_logger.warning("[ProofGossip] Missing block height for proofdata " +
                                         data.block_hash.GetHex().substr(0, 16) + "...");
                        return;
                    }

                    UtreexoProofMessage proof_msg;
                    proof_msg.block_hash = data.block_hash;
                    proof_msg.block_height = static_cast<uint32_t>(height_result.value());
                    proof_msg.accumulator_root_before = data.proof.accumulator_root_before;
                    proof_msg.accumulator_root_after.assign(
                        block_result.value().header.utreexo_root.begin(),
                        block_result.value().header.utreexo_root.end()
                    );
                    proof_msg.proof_data = data.proof;

                    if (!stateless_node->onProofResponse(peer_addr, proof_msg)) {
                        g_logger.warning("[ProofGossip] CSN rejected proofdata for block " +
                                         data.block_hash.GetHex().substr(0, 16) + "... from " + peer_addr);
                        return;
                    }

                    // onProofResponse returned true only after applying the
                    // requested proof. Receipt, announcements and cache hits
                    // alone carry no local preference.
                    p2p_service->get().record_verified_proof(
                        peer_addr, msg.source_session, proof_msg.block_height);
                    g_logger.info("[ProofGossip] Received proofdata for block " +
                                  data.block_hash.GetHex().substr(0, 16) + "... from " + peer_addr);
                };

                p2p_service->OnGetUtreexoProof = [bridge_node, chainstate_service, p2p_service,
                                                  proof_serving_budget_mutex, proof_serving_budget](
                    const std::string& peer_addr,
                    const ::P2PMessage& msg
                ) {
                    constexpr uint32_t PROOF_REQ_WINDOW_SECONDS = 5;
                    constexpr uint32_t MAX_GETUTXOPROOF_REQ_PER_WINDOW = 8;
                    constexpr uint32_t MAX_BLOCK_HASHES_PER_WINDOW = 64;
                    constexpr uint32_t MAX_PROOF_SERVING_VIOLATIONS = 3;

                    if (!bridge_node || !chainstate_service) {
                        g_logger.warning("[Bridge] getutxoproof ignored: bridge node not available");
                        return;
                    }

                    if (!p2p_service->get().peer_has_service_flags(peer_addr, ServiceFlags::NODE_UTREEXO)) {
                        g_logger.warning("[Bridge] getutxoproof rejected from non-utreexo peer " + peer_addr);
                        return;
                    }

                    GetUtreexoProofMessage request;
                    if (!request.deserialize(msg.payload) || !request.isValid()) {
                        g_logger.warning("[Bridge] Invalid getutxoproof request from " + peer_addr);
                        return;
                    }

                    // Deduplicate hashes in-request to reduce avoidable proof generation work.
                    GetUtreexoProofMessage deduped_request;
                    deduped_request.flags = request.flags;
                    deduped_request.block_hashes.reserve(request.block_hashes.size());
                    std::unordered_set<uint256> seen_hashes;
                    seen_hashes.reserve(request.block_hashes.size());
                    for (const auto& hash : request.block_hashes) {
                        if (seen_hashes.insert(hash).second) {
                            deduped_request.block_hashes.push_back(hash);
                        }
                    }
                    if (deduped_request.block_hashes.empty()) {
                        g_logger.warning("[Bridge] Empty getutxoproof request after dedupe from " + peer_addr);
                        return;
                    }
                    if (deduped_request.block_hashes.size() != request.block_hashes.size()) {
                        g_logger.warning("[Bridge] getutxoproof duplicate hashes from " + peer_addr +
                                         " (requested=" + std::to_string(request.block_hashes.size()) +
                                         " unique=" + std::to_string(deduped_request.block_hashes.size()) + ")");
                    }

                    // Per-peer serving budget to cap CPU-heavy proof generation requests.
                    bool over_budget = false;
                    uint32_t violations = 0;
                    {
                        std::lock_guard<std::mutex> lock(*proof_serving_budget_mutex);
                        auto& budget = (*proof_serving_budget)[peer_addr];
                        const auto now = std::chrono::steady_clock::now();
                        const bool window_expired =
                            budget.window_start.time_since_epoch().count() == 0 ||
                            now - budget.window_start >= std::chrono::seconds(PROOF_REQ_WINDOW_SECONDS);

                        if (window_expired) {
                            budget.window_start = now;
                            budget.proof_requests = 0;
                            budget.proof_hashes = 0;
                            budget.header_requests = 0;
                            budget.locator_hashes = 0;
                            budget.consecutive_violations = 0;
                        }

                        const uint32_t req_hashes = static_cast<uint32_t>(deduped_request.block_hashes.size());
                        if (budget.proof_requests + 1 > MAX_GETUTXOPROOF_REQ_PER_WINDOW ||
                            budget.proof_hashes + req_hashes > MAX_BLOCK_HASHES_PER_WINDOW) {
                            budget.consecutive_violations++;
                            violations = budget.consecutive_violations;
                            over_budget = true;
                        } else {
                            budget.proof_requests += 1;
                            budget.proof_hashes += req_hashes;
                        }
                    }

                    if (over_budget) {
                        g_logger.warning("[Bridge] getutxoproof rate-limit exceeded from " + peer_addr +
                                         " (violations=" + std::to_string(violations) + ")");
                        if (violations >= MAX_PROOF_SERVING_VIOLATIONS) {
                            g_logger.warning("[Bridge] Disconnecting peer for repeated getutxoproof abuse: " + peer_addr);
                            p2p_service->get().disconnect_peer(peer_addr);
                        }
                        return;
                    }

                    auto block_provider = [chainstate_service](const uint256& block_hash) -> std::optional<Block> {
                        auto block_result = chainstate_service->getBlockByHash(block_hash);
                        if (!block_result.ok()) {
                            return std::nullopt;
                        }
                        return block_result.value();
                    };

                    network::BridgeNode::ProofRequestResult proof_result;
                    try {
                        proof_result = bridge_node->HandleProofRequest(deduped_request, block_provider);
                    } catch (const std::exception& e) {
                        g_logger.error("[Bridge] Failed getutxoproof handling for " + peer_addr +
                                       ": " + std::string(e.what()));
                        return;
                    }

                    const bool request_plural =
                        (msg.command == MessageCommands::GETUTREEXOPROOFS);
                    const std::string response_command =
                        request_plural ? MessageCommands::UTREEXOPROOFS : MessageCommands::UTREEXOPROOF;

                    for (const auto& proof : proof_result.proofs) {
                        ::P2PMessage response;
                        response.command = response_command;
                        response.payload = proof.serialize();
                        response.checksum = 0;  // P2PManager computes checksum
                        if (!p2p_service->get().send_to_peer(peer_addr, response)) {
                            g_logger.warning("[Bridge] Failed sending " + response_command + " to " + peer_addr);
                            return;
                        }
                    }

                    // Send NACK for hashes rejected due to queue backpressure.
                    // This tells the peer to back off and retry after a delay.
                    if (!proof_result.backpressure_rejected.empty()) {
                        UtreexoProofNackMessage nack;
                        nack.reason = ProofNackReason::QUEUE_FULL;
                        nack.retry_after_ms = 5000;  // 5 seconds suggested delay
                        nack.block_hashes = std::move(proof_result.backpressure_rejected);

                        ::P2PMessage nack_msg;
                        nack_msg.command = MessageCommands::UTREEXOPROOF_NACK;
                        nack_msg.payload = nack.serialize();
                        nack_msg.checksum = 0;
                        if (!p2p_service->get().send_to_peer(peer_addr, nack_msg)) {
                            g_logger.warning("[Bridge] Failed sending utxoproofnack to " + peer_addr);
                        } else {
                            g_logger.info("[Bridge] Sent NACK for " +
                                          std::to_string(nack.block_hashes.size()) +
                                          " queue-full hash(es) to " + peer_addr);
                        }
                    }

                    g_logger.info("[Bridge] Served " + std::to_string(proof_result.proofs.size()) +
                                  " " + response_command + " message(s) to " + peer_addr);
                };

                p2p_service->OnGetUtreexoHeaders = [bridge_node, chainstate_service, p2p_service,
                                                    proof_serving_budget_mutex, proof_serving_budget](
                    const std::string& peer_addr,
                    const ::P2PMessage& msg
                ) {
                    constexpr uint32_t PROOF_REQ_WINDOW_SECONDS = 5;
                    constexpr uint32_t MAX_GETUTXOHDRS_REQ_PER_WINDOW = 4;
                    constexpr uint32_t MAX_LOCATOR_HASHES_PER_WINDOW = 200;
                    constexpr uint32_t MAX_PROOF_SERVING_VIOLATIONS = 3;

                    if (!bridge_node || !chainstate_service) {
                        g_logger.warning("[Bridge] getutxohdrs ignored: bridge node not available");
                        return;
                    }

                    if (!p2p_service->get().peer_has_service_flags(peer_addr, ServiceFlags::NODE_UTREEXO)) {
                        g_logger.warning("[Bridge] getutxohdrs rejected from non-utreexo peer " + peer_addr);
                        return;
                    }

                    GetUtreexoHeadersMessage request;
                    if (!request.deserialize(msg.payload) || !request.isValid()) {
                        g_logger.warning("[Bridge] Invalid getutxohdrs request from " + peer_addr);
                        return;
                    }

                    // Per-peer serving budget for header requests (prevents locator spam).
                    bool over_budget = false;
                    uint32_t violations = 0;
                    {
                        std::lock_guard<std::mutex> lock(*proof_serving_budget_mutex);
                        auto& budget = (*proof_serving_budget)[peer_addr];
                        const auto now = std::chrono::steady_clock::now();
                        const bool window_expired =
                            budget.window_start.time_since_epoch().count() == 0 ||
                            now - budget.window_start >= std::chrono::seconds(PROOF_REQ_WINDOW_SECONDS);

                        if (window_expired) {
                            budget.window_start = now;
                            budget.proof_requests = 0;
                            budget.proof_hashes = 0;
                            budget.header_requests = 0;
                            budget.locator_hashes = 0;
                            budget.consecutive_violations = 0;
                        }

                        const uint32_t locator_count = static_cast<uint32_t>(request.locator_hashes.size());
                        if (budget.header_requests + 1 > MAX_GETUTXOHDRS_REQ_PER_WINDOW ||
                            budget.locator_hashes + locator_count > MAX_LOCATOR_HASHES_PER_WINDOW) {
                            budget.consecutive_violations++;
                            violations = budget.consecutive_violations;
                            over_budget = true;
                        } else {
                            budget.header_requests += 1;
                            budget.locator_hashes += locator_count;
                        }
                    }

                    if (over_budget) {
                        g_logger.warning("[Bridge] getutxohdrs rate-limit exceeded from " + peer_addr +
                                         " (violations=" + std::to_string(violations) + ")");
                        if (violations >= MAX_PROOF_SERVING_VIOLATIONS) {
                            g_logger.warning("[Bridge] Disconnecting peer for repeated getutxohdrs abuse: " + peer_addr);
                            p2p_service->get().disconnect_peer(peer_addr);
                        }
                        return;
                    }

                    auto header_provider = [chainstate_service](const uint256& hash) -> std::optional<BlockHeader> {
                        ChainDB* chain_db = chainstate_service->GetChainDB();
                        if (!chain_db) {
                            return std::nullopt;
                        }
                        auto header_result = chain_db->getHeader(hash);
                        if (!header_result.ok()) {
                            return std::nullopt;
                        }
                        return header_result.value();
                    };

                    auto header_by_height_provider = [chainstate_service](uint32_t height) -> std::optional<BlockHeader> {
                        ChainDB* chain_db = chainstate_service->GetChainDB();
                        if (!chain_db) {
                            return std::nullopt;
                        }
                        auto hash_result = chain_db->getBlockHashByHeight(static_cast<int>(height));
                        if (!hash_result.ok()) {
                            return std::nullopt;
                        }
                        auto header_result = chain_db->getHeader(hash_result.value());
                        if (!header_result.ok()) {
                            return std::nullopt;
                        }
                        return header_result.value();
                    };

                    UtreexoHeadersMessage headers;
                    try {
                        headers = bridge_node->HandleHeadersRequest(
                            request,
                            header_provider,
                            header_by_height_provider
                        );
                    } catch (const std::exception& e) {
                        g_logger.error("[Bridge] Failed getutxohdrs handling for " + peer_addr +
                                       ": " + std::string(e.what()));
                        return;
                    }

                    ::P2PMessage response;
                    response.command = "utxohdrs";
                    response.payload = headers.serialize();
                    response.checksum = 0;  // P2PManager computes checksum
                    if (!p2p_service->get().send_to_peer(peer_addr, response)) {
                        g_logger.warning("[Bridge] Failed sending utxohdrs to " + peer_addr);
                        return;
                    }

                    g_logger.info("[Bridge] Served utxohdrs (" +
                                  std::to_string(headers.headers.size()) +
                                  " headers) to " + peer_addr);
                };

                // Phase P.3: OnUtxoBlock — CSN receives block + utreexo proof combined
                // With windowed IBD, blocks arrive out of order. Buffer and validate sequentially.
                if (stateless_node) {
                    auto block_download_for_csn = ctx_.block_download;
                    auto parallel_download_for_csn = ctx_.parallel_block_download;

                    // Reorder buffer: blocks arrive out of order, validate in height order
                    struct PendingUtxoBlock {
                        Block block;
                        UtreexoProofMessage proof_msg;
                        std::string peer_addr;
                        std::optional<consensus::UtreexoTransitionProof> transition_proof;
                        uint64_t source_session{0};
                        FilePosition stored_pos;
                    };
                    struct CsnReorgValidationState {
                        bool active{false};
                        uint64_t generation{0};
                        uint32_t fork_height{0};
                        uint256 fork_hash;
                        uint32_t next_height{0};
                        std::optional<consensus::UtreexoForest> scratch_forest;
                        std::map<uint32_t, PendingUtxoBlock> pending;

                        void Reset() {
                            ++generation;
                            active = false;
                            fork_height = 0;
                            fork_hash.SetNull();
                            next_height = 0;
                            scratch_forest.reset();
                            pending.clear();
                        }
                    };
                    auto pending_blocks = std::make_shared<std::map<uint32_t, PendingUtxoBlock>>();
                    auto reorg_state = std::make_shared<CsnReorgValidationState>();
                    auto next_validate_height = std::make_shared<uint32_t>(
                        block_download_for_csn ? block_download_for_csn->GetLocalTipHeight() + 1 : 1
                    );
                    auto buffer_mutex = std::make_shared<std::mutex>();
                    auto pending_count_for_scheduler = std::make_shared<std::atomic<size_t>>(0);
                    auto frontier_refresh_height = std::make_shared<uint32_t>(0);
                    // Retry budget: prevent infinite re-request loop on persistent proof failure
                    auto retry_counts = std::make_shared<std::unordered_map<uint32_t, uint32_t>>();
                    constexpr uint32_t MAX_RETRIES_PER_HEIGHT = 3;
                    auto header_chain_for_csn = ctx_.header_chain;
                    auto p2p_service_for_csn = p2p_service;

                    // ── #377 (CSN throughput): validation moves OFF the P2P dispatch
                    // thread onto ONE ordered worker (forest state is sequential).
                    // The dispatch handler only parses, routes backfill, buffers and
                    // notifies; heavy work (proof validation, block accept, checkpoint
                    // persistence) and ALL forest mutations run on the worker.
                    auto csn_reorg_reset_to = std::make_shared<std::optional<uint32_t>>();
                    auto csn_should_use_transition_proof = [](const auto& pending) {
                        return daemon_helpers::ShouldUseTransitionProof(
                            pending.proof_msg.proof_data,
                            pending.transition_proof
                        );
                    };
                    auto csn_request_frontier_headers = [header_chain_for_csn,
                                                         p2p_service_for_csn,
                                                         frontier_refresh_height,
                                                         buffer_mutex](
                        const std::string& source_peer, uint32_t validated_height) {
                        if (!header_chain_for_csn || !p2p_service_for_csn) {
                            return;
                        }
                        // #441: copy under the selector's lock.
                        consensus::HeaderIndexEntry best_header_copy{};
                        if (!header_chain_for_csn->GetBestHeaderCopy(best_header_copy) ||
                            validated_height < best_header_copy.height) {
                            return;
                        }
                        {
                            std::lock_guard<std::mutex> fl(*buffer_mutex);
                            if (*frontier_refresh_height >= validated_height) {
                                return;
                            }
                            *frontier_refresh_height = validated_height;
                        }
                        if (p2p_service_for_csn->RequestHeaders(
                                source_peer, consensus::HeaderRequestMode::REFRESH,
                                "csn-frontier")) {
                            g_logger.info("[CSN] Reached known header frontier at height " +
                                          std::to_string(validated_height) + " via " + source_peer +
                                          " — requested headers refresh");
                        }
                    };

                    // Global scheduler Tick() runs in multiple places; account for
                    // CSN pending-buffer occupancy in every request decision.
                    if (block_download_for_csn) {
                        block_download_for_csn->SetExternalBackpressureCallback(
                            [pending_count_for_scheduler]() -> size_t {
                                return pending_count_for_scheduler->load(std::memory_order_relaxed);
                            }
                        );
                    }

                    // ActivateBestChain publishes this after committing a CSN
                    // reorg. Consume it while holding buffer_mutex before either
                    // the worker drains speculative state or the P2P dispatcher
                    // classifies a newly-arrived block. The dispatcher-side call
                    // is load-bearing: without it, the first block of a second
                    // reorg can be buffered into the completed plan, then erased
                    // when the worker eventually observes the reset (#509).
                    auto csn_consume_reorg_reset_locked =
                        [chainstate_service, reorg_state, next_validate_height,
                         pending_blocks, pending_count_for_scheduler,
                         retry_counts]() -> bool {
                            const uint32_t reset_h =
                                chainstate_service->ConsumeCSNReorgResetHeight();
                            if (reset_h == 0) {
                                return false;
                            }
                            reorg_state->Reset();
                            *next_validate_height = reset_h;
                            pending_blocks->clear();
                            pending_count_for_scheduler->store(
                                0, std::memory_order_relaxed);
                            retry_counts->clear();
                            g_logger.info(
                                "[CSN] Reorg committed; validation cursor reset to " +
                                std::to_string(reset_h));
                            return true;
                        };

                    auto csn_drain_step = [stateless_node, chainstate_service, block_relay, p2p_service_for_csn,
                                           block_download_for_csn, pending_blocks, buffer_mutex,
                                           reorg_state, header_chain_for_csn,
                                           next_validate_height, retry_counts,
                                           pending_count_for_scheduler, csn_reorg_reset_to,
                                           csn_consume_reorg_reset_locked,
                                           csn_should_use_transition_proof,
                                           csn_request_frontier_headers]() -> bool {
                        std::unique_lock<std::mutex> lk(*buffer_mutex);

                        // Consume ABC's successful-reorg signal before looking at
                        // speculative work, otherwise a completed plan with no next
                        // buffered block would keep returning early forever.
                        csn_consume_reorg_reset_locked();

                        // A competing branch is validated against an isolated forest.
                        // Nothing in this lane may mutate the canonical forest or tip;
                        // ActivateBestChain remains the sole canonical reorg owner.
                        if (reorg_state->active) {
                            uint256 active_fork_hash;
                            if (!consensus::GetActiveChainHashAtHeight(
                                    chainstate_service->GetActiveTip(),
                                    reorg_state->fork_height,
                                    active_fork_hash) ||
                                active_fork_hash != reorg_state->fork_hash) {
                                g_logger.warning("[CSN-ReorgPlan] Active-chain anchor changed; discarding stale plan");
                                reorg_state->Reset();
                            } else {
                                if (!reorg_state->scratch_forest.has_value()) {
                                    auto* cdb = chainstate_service->GetChainDB();
                                    consensus::UtreexoForest restored;
                                    std::string restore_error;
                                    // #579 core fix: resolve every replay-range hash by
                                    // IDENTITY (pprev ancestry from the active tip) instead
                                    // of the persisted height index, which can stay stale
                                    // across reorgs. A restore whose [checkpoint..fork]
                                    // replay range crossed an EARLIER reorg pulled the
                                    // rewritten index's hashes and failed
                                    // ("replay-missing-header-at-N"), so no spend targets
                                    // were ever persisted, ABC's reorg_plan_validated gate
                                    // stayed shut, and the CSN wedged permanently. The
                                    // range [checkpoint..fork_height] is common history —
                                    // ancestors of the active tip — and the anchor was
                                    // verified against that same tip walk just above.
                                    const CBlockIndex* replay_anchor_tip =
                                        chainstate_service->GetActiveTip();
                                    storage::BlockHashAtHeightResolver resolve_by_ancestry =
                                        [replay_anchor_tip](uint32_t height,
                                                            uint256& out_hash) -> bool {
                                        return consensus::GetActiveChainHashAtHeight(
                                            replay_anchor_tip, height, out_hash);
                                    };
                                    if (!cdb || storage::RestoreHistoricalForest(
                                            *cdb, reorg_state->fork_height,
                                            restored, restore_error,
                                            resolve_by_ancestry) != Status::Ok) {
                                        g_logger.error("[CSN-ReorgPlan] Failed to restore scratch forest at fork " +
                                                       std::to_string(reorg_state->fork_height) + ": " +
                                                       restore_error);
                                        reorg_state->Reset();
                                        pending_count_for_scheduler->store(
                                            pending_blocks->size(), std::memory_order_relaxed);
                                        return false;
                                    }
                                    reorg_state->scratch_forest.emplace(std::move(restored));
                                    g_logger.info("[CSN-ReorgPlan] Scratch forest anchored at height " +
                                                  std::to_string(reorg_state->fork_height));
                                }

                                auto rit = reorg_state->pending.find(reorg_state->next_height);
                                if (rit == reorg_state->pending.end()) {
                                    pending_count_for_scheduler->store(
                                        pending_blocks->size() + reorg_state->pending.size(),
                                        std::memory_order_relaxed);
                                    return false;
                                }

                                PendingUtxoBlock pending = std::move(rit->second);
                                reorg_state->pending.erase(rit);
                                const uint32_t h = reorg_state->next_height;
                                const uint64_t generation = reorg_state->generation;
                                consensus::UtreexoForest scratch = *reorg_state->scratch_forest;
                                pending_count_for_scheduler->store(
                                    pending_blocks->size() + reorg_state->pending.size(),
                                    std::memory_order_relaxed);
                                lk.unlock();

                                const bool use_transition_proof =
                                    csn_should_use_transition_proof(pending);
                                const auto& targets = use_transition_proof
                                    ? pending.transition_proof->deletion_targets
                                    : pending.proof_msg.proof_data.spend_proof.targets;
                                consensus::UtreexoDelta utreexo_delta;
                                std::string delta_error;
                                bool valid = false;
                                if (!BuildStatelessUtreexoDelta(
                                        scratch, pending.block, h, targets,
                                        utreexo_delta, delta_error)) {
                                    g_logger.error("[CSN-ReorgPlan] Failed to build Utreexo delta at height " +
                                                   std::to_string(h) + ": " + delta_error);
                                } else if (use_transition_proof) {
                                    network::StatelessNode scratch_node(&scratch);
                                    valid = scratch_node.ValidateWithTransitionProof(
                                        pending.block, pending.proof_msg,
                                        *pending.transition_proof,
                                        GetPeerID(pending.peer_addr));
                                    if (valid && !pending.transition_proof->deletion_targets.empty()) {
                                        valid = scratch_node.ReplayBlock(
                                            pending.block, h,
                                            pending.transition_proof->deletion_targets,
                                            &pending.proof_msg.proof_data.spent_outputs);
                                    }
                                } else {
                                    valid = stateless_node->ValidateProofIntoForest(
                                        pending.block, pending.proof_msg, scratch);
                                }

                                if (!valid) {
                                    g_logger.error("[CSN-ReorgPlan] Speculative proof validation failed at height " +
                                                   std::to_string(h));
                                    if (block_download_for_csn) {
                                        block_download_for_csn->MarkBlockInvalid(
                                            pending.proof_msg.block_hash);
                                    }
                                    lk.lock();
                                    if (reorg_state->generation == generation) {
                                        reorg_state->Reset();
                                    }
                                    pending_count_for_scheduler->store(
                                        pending_blocks->size(), std::memory_order_relaxed);
                                    return false;
                                }

                                // Persist replay and delta material first. Body metadata
                                // is the visibility marker used by ABC's candidate import,
                                // so publish it only after both sidecars are durable.
                                const std::string replay_blob = SerializeCsnReplayData(
                                    targets,
                                    pending.proof_msg.proof_data.spent_outputs,
                                    pending.proof_msg.proof_data.spend_proof.format_version);
                                std::string delta_blob;
                                if (!SerializeUtreexoDelta(
                                        utreexo_delta, delta_blob, delta_error)) {
                                    g_logger.error("[CSN-ReorgPlan] Failed to serialize Utreexo delta at height " +
                                                   std::to_string(h) + ": " + delta_error);
                                    return false;
                                }
                                auto* cdb = chainstate_service->GetChainDB();
                                {
                                    auto replay_records_lock = chainstate_service->LockCsnReplayRecords();
                                    ChainWriteToken token;
                                    rocksdb::WriteBatch batch;
                                    const Status replay_status = cdb
                                        ? cdb->putCSNSpendTargets(
                                              token, pending.proof_msg.block_hash,
                                              replay_blob, &batch)
                                        : Status::Internal;
                                    if (replay_status == Status::Ok) {
                                        batch.Put(
                                            MakeUtreexoDeltaUndoKey(
                                                pending.proof_msg.block_hash),
                                            delta_blob);
                                        batch.Put(
                                            consensus::CsnSpeculativeProofMarkerKey(
                                                pending.proof_msg.block_hash),
                                            consensus::CSN_SPECULATIVE_PROOF_MARKER_VALUE);
                                    }
                                    if (replay_status != Status::Ok ||
                                        cdb->writeBatch(token, std::move(batch), true) != Status::Ok) {
                                        g_logger.error("[CSN-ReorgPlan] Failed to persist replay and delta data at height " +
                                                       std::to_string(h));
                                        return false;
                                    }
                                }

                                CBlockIndex* staged = chainstate_service->AddBlockIndex(
                                    pending.block.header, h);
                                if (!staged) {
                                    g_logger.error("[CSN-ReorgPlan] Failed to stage block index at height " +
                                                   std::to_string(h));
                                    return false;
                                }
                                chainstate_service->PersistStoredBodyPosition(
                                    pending.proof_msg.block_hash, pending.stored_pos);
                                // A raw receipt is not completed ordered proof work.
                                // Only the successful proof + durable sidecars above
                                // may suppress competing-frontier receipt retries.
                                // A concurrent explicit retry can make this a no-op;
                                // that retry will deliver another owned receipt.
                                if (block_download_for_csn &&
                                    chainstate_service->hasBlockByHash(pending.proof_msg.block_hash)) {
                                    block_download_for_csn->AcknowledgeStatelessProofStaged(
                                        pending.proof_msg.block_hash);
                                }

                                lk.lock();
                                if (!reorg_state->active ||
                                    reorg_state->generation != generation ||
                                    reorg_state->next_height != h) {
                                    g_logger.info("[CSN-ReorgPlan] Plan changed while validating; staged block left non-canonical");
                                    return false;
                                }
                                reorg_state->scratch_forest.emplace(std::move(scratch));
                                ++reorg_state->next_height;
                                pending_count_for_scheduler->store(
                                    pending_blocks->size() + reorg_state->pending.size(),
                                    std::memory_order_relaxed);
                                g_logger.info("[CSN-ReorgPlan] Validated and staged competing block at height " +
                                              std::to_string(h));
                                lk.unlock();
                                if (block_download_for_csn) {
                                    block_download_for_csn->Tick();
                                }
                                return true;
                            }
                        }

                        // (1) Competing-branch reorg command posted by dispatch — the
                        // forest restore MUST run on this thread (forest ops are
                        // single-threaded by design; dispatch never touches them).
                        if (csn_reorg_reset_to->has_value()) {
                            const uint32_t reset_to = **csn_reorg_reset_to;
                            csn_reorg_reset_to->reset();
                            const uint32_t fork_height = (reset_to > 0) ? (reset_to - 1) : 0;
                            std::string rewind_error;
                            if (!chainstate_service->RestoreUtreexoCheckpoint(fork_height, rewind_error)) {
                                g_logger.error("[CSN] Failed to restore fork-point checkpoint at height " +
                                              std::to_string(fork_height) + ": " + rewind_error);
                                pending_blocks->erase(reset_to);
                                pending_count_for_scheduler->store(
                                    pending_blocks->size(), std::memory_order_relaxed);
                                return false;
                            }
                            stateless_node->SyncToForestState(fork_height);
                            g_logger.info("[CSN] Restored stateless pre-state to fork checkpoint height " +
                                          std::to_string(fork_height));
                            // Preserve the competing block itself across the buffer clear.
                            std::optional<PendingUtxoBlock> keep;
                            auto kit = pending_blocks->find(reset_to);
                            if (kit != pending_blocks->end()) {
                                keep.emplace(std::move(kit->second));
                            }
                            pending_blocks->clear();
                            if (keep.has_value()) {
                                (*pending_blocks)[reset_to] = std::move(*keep);
                            }
                            *next_validate_height = reset_to;
                            retry_counts->clear();
                            pending_count_for_scheduler->store(
                                pending_blocks->size(), std::memory_order_relaxed);
                        }

                        // (2) Active-tip cursor sync (moved from dispatch): after an
                        // AssumeUTXO snapshot restore — or after ConnectTip's stateless
                        // path connected blocks the worker never saw (coinbase-only
                        // forward-connect) — the tip legitimately moves ahead of the
                        // cursor; keep the ordered cursor aligned.
                        if (const auto* active_tip = chainstate_service->GetActiveTip()) {
                            if (active_tip->height >= 0) {
                                const uint32_t active_next =
                                    static_cast<uint32_t>(active_tip->height) + 1;
                                if (active_next > *next_validate_height) {
                                    g_logger.info("[CSN] Active-tip cursor sync: next_validate_height " +
                                                  std::to_string(*next_validate_height) + " -> " +
                                                  std::to_string(active_next));
                                    *next_validate_height = active_next;
                                    // #380: the stump is a StatelessNode-local cache of
                                    // the SHARED forest. Whenever the tip advanced via a
                                    // path other than this worker (ConnectTip stateless
                                    // connects mutate the shared forest directly), the
                                    // stump goes stale — every DineroTX forward run died
                                    // at the first spend block (55706) because step 2
                                    // compared the canonical root_before against a stump
                                    // still at the snapshot base. Re-derive it from the
                                    // (already-advanced) shared forest at every jump.
                                    stateless_node->SyncToForestState(active_tip->height);
                                    g_logger.info("[CSN] Stump re-derived from shared forest at height " +
                                                  std::to_string(active_tip->height) + " (#380)");
                                }
                            }
                        }

                        // (4) Prune entries below the cursor (stale duplicates).
                        while (!pending_blocks->empty() &&
                               pending_blocks->begin()->first < *next_validate_height) {
                            pending_blocks->erase(pending_blocks->begin());
                        }

                        // (5) Take exactly the cursor item, release the lock, validate.
                        auto it = pending_blocks->find(*next_validate_height);
                        if (it == pending_blocks->end()) {
                            pending_count_for_scheduler->store(
                                pending_blocks->size(), std::memory_order_relaxed);
                            return false;
                        }
                        if (it->second.proof_msg.block_height != *next_validate_height) {
                            pending_blocks->erase(it);
                            return true;
                        }
                        PendingUtxoBlock pending = std::move(it->second);
                        pending_blocks->erase(it);
                        const uint32_t h = *next_validate_height;
                        pending_count_for_scheduler->store(
                            pending_blocks->size(), std::memory_order_relaxed);
                        lk.unlock();

                        // Proof validation below mutates the canonical forest, before
                        // BlockAcceptor gets to reject persistent invalidity. A stored
                        // body can be refetched after invalidate/restart, so check that
                        // decision here too. Serialize the check, forest mutation and
                        // block publication with invalidation/activation; a dispatcher
                        // check alone races an RPC rollback while this item is queued.
                        // buffer_mutex is released before acquiring this lock, and the
                        // activation lock is released before touching the queue again.
                        auto activation_lock =
                            chainstate_service->AcquireBlockIngressActivationLock();
                        auto* proof_db = chainstate_service->GetChainDB();
                        if (!proof_db) {
                            g_logger.error("[CSN] Cannot check canonical proof eligibility without ChainDB");
                            return false;
                        }
                        const auto metadata = proof_db->getHeaderMetadata(pending.proof_msg.block_hash);
                        if (metadata.status() != Status::Ok && metadata.status() != Status::NotFound) {
                            g_logger.error("[CSN] Cannot read canonical proof block status at height " +
                                           std::to_string(h));
                            return false;
                        }
                        const auto* known = chainstate_service->FindBlockIndex(pending.proof_msg.block_hash);
                        const uint32_t failure_flags =
                            ((metadata.status() == Status::Ok ? metadata.value().status_flags : 0u) |
                             (known ? known->status : 0u)) & (BLOCK_FAILED_VALID | BLOCK_FAILED_CHILD);
                        if (failure_flags != 0) {
                            g_logger.info("[CSN] Skipping canonical proof for invalidated block " +
                                          pending.proof_msg.block_hash.GetHex());
                            return true;
                        }
                        const auto* proof_tip = chainstate_service->GetActiveTip();
                        if (!proof_tip || proof_tip->height < 0 ||
                            static_cast<uint64_t>(proof_tip->height) + 1 != h ||
                            !chainstate_service->ExtendsActiveTipLocked(pending.block.header.prev_block_hash)) {
                            g_logger.info("[CSN] Discarding stale forward proof at height " +
                                          std::to_string(h) + "; active parent changed");
                            activation_lock.unlock();
                            if (block_download_for_csn) {
                                block_download_for_csn->ReRequestBlock(pending.proof_msg.block_hash);
                            }
                            return true;
                        }
                        const uint256 proof_parent_hash = proof_tip->hash;
                        const int proof_parent_height = proof_tip->height;

                        uint64_t peer_id = GetPeerID(pending.peer_addr);
                            const bool use_transition_proof = csn_should_use_transition_proof(pending);
                            const auto& replay_targets =
                                use_transition_proof
                                    ? pending.transition_proof->deletion_targets
                                    : pending.proof_msg.proof_data.spend_proof.targets;
                            consensus::UtreexoDelta utreexo_delta;
                            std::string delta_error;
                            auto* forest_owner = chainstate_service->GetConsensusUTXOSet();
                            if (!forest_owner) {
                                g_logger.error("[CSN] Consensus forest unavailable at height " +
                                               std::to_string(h));
                                return false;
                            }
                            // Proof verification advances the live CSN forest before
                            // chainstate accepts/connects this body. Keep an exact
                            // pre-proof state so any later failure leaves the forest
                            // and proof cursor at the active parent.
                            auto forest_before_proof = [&] {
                                auto forest_lock = forest_owner->LockForestShared();
                                return forest_owner->GetForest().clone();
                            }();
                            const uint32_t sync_height_before_proof =
                                stateless_node->GetSyncHeight();
                            auto restore_unconnected_proof = [&] {
                                forest_owner->ReplaceForestGuarded(forest_before_proof.clone());
                                stateless_node->SyncToForestState(sync_height_before_proof);
                            };
                            auto restore_if_parent_unchanged = [&] {
                                const auto* active = chainstate_service->GetActiveTip();
                                if (active && active->height == proof_parent_height &&
                                    active->hash == proof_parent_hash) {
                                    restore_unconnected_proof();
                                }
                            };
                            // Also restore on exceptional exits before ingress commits.
                            // Dismiss immediately when the active tip changes: copying
                            // the old forest over a connected descendant is unsafe.
                            struct ProofRestoreGuard {
                                std::function<void()> restore;
                                ~ProofRestoreGuard() { if (restore) restore(); }
                                void dismiss() { restore = {}; }
                            } proof_guard{restore_if_parent_unchanged};
                            auto* forest_before = stateless_node->GetForest();
                            bool valid = forest_before && BuildStatelessUtreexoDelta(
                                *forest_before, pending.block, h, replay_targets,
                                utreexo_delta, delta_error);
                            if (!valid) {
                                g_logger.error("[CSN] Failed to build Utreexo delta at height " +
                                               std::to_string(h) + ": " + delta_error);
                            } else if (use_transition_proof) {
                                valid = stateless_node->ValidateWithTransitionProof(
                                    pending.block, pending.proof_msg,
                                    pending.transition_proof.value(), peer_id);
                                if (valid &&
                                    !pending.transition_proof->deletion_targets.empty()) {
                                    valid = stateless_node->ReplayBlock(
                                        pending.block, h,
                                        pending.transition_proof->deletion_targets,
                                        &pending.proof_msg.proof_data.spent_outputs);
                                }
                            } else {
                                valid = stateless_node->ValidateUtreexoProof(
                                    pending.block, pending.proof_msg, peer_id);
                            }
                            if (valid) {
                                g_logger.info("[CSN] Block " + pending.proof_msg.block_hash.GetHex().substr(0, 16) +
                                             "... validated with " +
                                             (use_transition_proof ? "transition" : "batch") +
                                             " proof (height=" +
                                             std::to_string(h) + ")");
                                // Keep StatelessNode's notion of sync height aligned with
                                // the ordered CSN validation cursor. Without this, stale
                                // proofdata for already-applied historical heights bypasses
                                // the stale-proof filter and gets treated as malicious.
                                stateless_node->SetSyncHeight(h);
                                // Persist the validated proof payload with the block so
                                // later ConnectTip replays have the stateless spend data.
                                pending.block.utreexo = pending.proof_msg.proof_data;

                                // Publish the hash-anchored replay and delta records before
                                // ProcessIncomingBlockHex can make transaction-valid
                                // metadata durable. Startup and reorg recovery require
                                // these sidecars, so the inverse order leaves a crash
                                // window with a visible block that cannot be replayed.
                                auto* cdb = chainstate_service->GetChainDB();
                                if (!cdb) {
                                    g_logger.error("[CSN] ChainDB unavailable while persisting replay and delta data at height " +
                                                   std::to_string(h));
                                    return false;
                                }
                                const std::string replay_blob = SerializeCsnReplayData(
                                    replay_targets,
                                    pending.proof_msg.proof_data.spent_outputs,
                                    pending.proof_msg.proof_data.spend_proof.format_version);
                                std::string delta_blob;
                                if (!SerializeUtreexoDelta(
                                        utreexo_delta, delta_blob, delta_error)) {
                                    g_logger.error("[CSN] Failed to serialize Utreexo delta at height " +
                                                   std::to_string(h) + ": " + delta_error);
                                    return false;
                                }
                                {
                                    auto replay_records_lock = chainstate_service->LockCsnReplayRecords();
                                    ChainWriteToken replay_token;
                                    rocksdb::WriteBatch replay_batch;
                                    const Status prepare_status = cdb->putCSNSpendTargets(
                                        replay_token,
                                        pending.proof_msg.block_hash,
                                        replay_blob,
                                        &replay_batch);
                                    if (prepare_status == Status::Ok) {
                                        replay_batch.Put(
                                            MakeUtreexoDeltaUndoKey(
                                                pending.proof_msg.block_hash),
                                            delta_blob);
                                    }
                                    if (prepare_status != Status::Ok ||
                                        cdb->writeBatch(
                                            replay_token, std::move(replay_batch), true) != Status::Ok) {
                                        g_logger.error("[CSN] Failed to persist replay and delta data before block publication at height " +
                                                       std::to_string(h));
                                        return false;
                                    }
                                }

                                std::string block_serialized = pending.block.Serialize();
                                std::string blockHex;
                                blockHex.reserve(block_serialized.size() * 2);
                                for (unsigned char byte : block_serialized) {
                                    char buf[3];
                                    snprintf(buf, sizeof(buf), "%02x", byte);
                                    blockHex += buf;
                                }
                                const bool accepted = chainstate_service->ProcessIncomingBlockHex(
                                    blockHex, pending.peer_addr);
                                const CBlockIndex* connected_tip = chainstate_service->GetActiveTip();
                                const bool pending_is_tip = accepted && connected_tip &&
                                    connected_tip->height == static_cast<int>(h) &&
                                    connected_tip->hash == pending.proof_msg.block_hash;
                                if (!pending_is_tip) {
                                    const bool still_at_parent = connected_tip &&
                                        connected_tip->height == proof_parent_height &&
                                        connected_tip->hash == proof_parent_hash;
                                    if (still_at_parent) {
                                        restore_unconnected_proof();
                                        proof_guard.dismiss();
                                        chainstate_service->ForgetCompletedBlockForRetry(
                                            pending.proof_msg.block_hash);
                                    } else {
                                        proof_guard.dismiss();
                                        // ProcessIncoming may recursively connect an
                                        // orphan descendant before returning. Never
                                        // roll its committed forest back to this h-1
                                        // snapshot or write an h checkpoint from it.
                                        const CBlockIndex* ancestor = connected_tip;
                                        while (ancestor && ancestor->height > static_cast<int>(h)) {
                                            ancestor = ancestor->pprev;
                                        }
                                        if (accepted && ancestor &&
                                            ancestor->height == static_cast<int>(h) &&
                                            ancestor->hash == pending.proof_msg.block_hash) {
                                            stateless_node->SyncToForestState(connected_tip->height);
                                            activation_lock.unlock();
                                            p2p_service_for_csn->get().record_verified_proof(
                                                pending.peer_addr, pending.source_session, h);
                                            chainstate_service->DispatchQueuedCsnBodyRefetches();
                                            {
                                                std::lock_guard<std::mutex> rl(*buffer_mutex);
                                                *next_validate_height = std::max(
                                                    *next_validate_height,
                                                    static_cast<uint32_t>(connected_tip->height) + 1);
                                            }
                                            if (block_download_for_csn) block_download_for_csn->Tick();
                                            return true;
                                        }
                                    }
                                    g_logger.warning("[CSN] Proof-valid body did not connect at height " +
                                                     std::to_string(h) + "; retaining active-parent cursor");
                                    activation_lock.unlock();
                                    chainstate_service->DispatchQueuedCsnBodyRefetches();
                                    if (still_at_parent && block_download_for_csn) {
                                        block_download_for_csn->ReRequestBlock(
                                            pending.proof_msg.block_hash);
                                        block_download_for_csn->Tick();
                                    }
                                    return false;
                                }
                                proof_guard.dismiss();
                                if (block_download_for_csn) {
                                    block_download_for_csn->MarkBlockConnected(
                                        pending.proof_msg.block_hash
                                    );
                                }
                                if (block_relay) {
                                    block_relay->AnnounceBlock(pending.proof_msg.block_hash);
                                }

                                // Persist a full post-connect forest checkpoint only
                                // at configured anchors. UD sidecars are durable every
                                // block, so restore can replay between anchors.
                                const uint32_t checkpoint_interval =
                                    GetConfig().utreexo_checkpoint_interval > 1
                                        ? GetConfig().utreexo_checkpoint_interval : 1;
                                if (static_cast<uint64_t>(h) % checkpoint_interval == 0) {
                                    ChainWriteToken ckpt_token;
                                    rocksdb::WriteBatch ckpt_batch;
                                    bool persist_ready = true;
                                    if (auto* forest = stateless_node->GetForest()) {
                                        auto forest_data = forest->serialize();
                                        chainstate_service->RecordCsnForestCheckpoint(forest_data.size());
                                        auto ckpt_status = cdb->putUtreexoCheckpoint(
                                            ckpt_token,
                                            static_cast<int>(h),
                                            forest_data,
                                            &ckpt_batch);
                                        persist_ready = persist_ready && (ckpt_status == Status::Ok);
                                    } else {
                                        persist_ready = false;
                                    }

                                    if (persist_ready) {
                                        auto write_status = cdb->writeBatch(ckpt_token, std::move(ckpt_batch), true);
                                        if (write_status != Status::Ok) {
                                            g_logger.warning("[CSN] Failed to persist post-connect checkpoint");
                                        }
                                    } else {
                                        g_logger.warning("[CSN] Failed preparing post-connect checkpoint batch");
                                    }
                                }
                            }
                        if (!valid) {
                            restore_unconnected_proof();
                            proof_guard.dismiss();
                        }
                        activation_lock.unlock();
                        chainstate_service->DispatchQueuedCsnBodyRefetches();
                        if (valid) {
                            // Block ingress committed this validated proof. Never
                            // take the peer lock while holding the activation lock.
                            p2p_service_for_csn->get().record_verified_proof(
                                pending.peer_addr, pending.source_session, h);
                            csn_request_frontier_headers(pending.peer_addr, h);
                            {
                                std::lock_guard<std::mutex> rl(*buffer_mutex);
                                if (*next_validate_height == h) {
                                    (*next_validate_height)++;
                                }
                            }
                            // Refill the download window promptly — drained slots must
                            // turn into new getdata without waiting for the next arrival.
                            if (block_download_for_csn) {
                                block_download_for_csn->Tick();
                            }
                            return true;
                        }
                        const uint256 failed_hash = pending.proof_msg.block_hash;

                        // #579 pass 2: a proof that fails only because our forest is
                        // still on a stale branch during a reorg (root_before mismatch)
                        // is NOT a bad block — a new-branch block above the fork cannot
                        // connect until ActivateBestChain rewinds us to the fork point.
                        // Counting these toward the retry cap poisons the very reorg that
                        // would fix it: MarkBlockInvalid stops the scheduler re-requesting
                        // and the "halting CSN IBD" branch stops the worker draining, so
                        // ABC never gets the fork-range bodies it needs to select a
                        // candidate above our tip. Detect the reorg-lag window: the best
                        // header chain holds a DIFFERENT block at our active-tip height,
                        // i.e. our tip is on the losing branch. In that window re-request
                        // and keep draining WITHOUT counting toward either terminal state
                        // (retry_counts is not incremented). Outside it, behavior is
                        // exactly as before — genuine bad blocks still get marked after
                        // MAX_RETRIES. No CBlockIndex/consensus state is touched here.
                        bool reorg_lag_window = false;
                        uint32_t lag_tip_height = 0;
                        if (chainstate_service && header_chain_for_csn) {
                            if (const CBlockIndex* tip = chainstate_service->GetActiveTip()) {
                                lag_tip_height = static_cast<uint32_t>(tip->height);
                                consensus::HeaderIndexEntry hdr{};
                                if (header_chain_for_csn->GetHeaderAtHeightCopy(lag_tip_height, hdr) &&
                                    hdr.hash != tip->hash) {
                                    reorg_lag_window = true;
                                }
                            }
                        }
                        if (reorg_lag_window) {
                            g_logger.warning("[CSN] Proof failed at height " + std::to_string(h) +
                                             " during a reorg-lag window (best header forks at/below "
                                             "active tip " + std::to_string(lag_tip_height) +
                                             ") — re-requesting without invalidating; ABC reorgs "
                                             "once the fork range connects (#579)");
                            if (block_download_for_csn) {
                                block_download_for_csn->ReRequestBlock(failed_hash);
                                block_download_for_csn->Tick();
                            }
                            return false;
                        }

                        uint32_t attempts = 0;
                        {
                            std::lock_guard<std::mutex> rl(*buffer_mutex);
                            attempts = ++(*retry_counts)[h];
                        }
                        g_logger.error("[CSN] Invalid utreexo proof at height " +
                                      std::to_string(h) + " from " + pending.peer_addr +
                                      " (attempt " + std::to_string(attempts) + "/" +
                                      std::to_string(MAX_RETRIES_PER_HEIGHT) + ")");
                        if (block_download_for_csn) {
                            if (attempts >= MAX_RETRIES_PER_HEIGHT) {
                                g_logger.error("[CSN] Proof failed " + std::to_string(attempts) +
                                              "x at height " + std::to_string(h) +
                                              " — halting CSN IBD to avoid infinite loop");
                                block_download_for_csn->MarkBlockInvalid(failed_hash);
                            } else {
                                block_download_for_csn->ReRequestBlock(failed_hash);
                            }
                        }
                        return false;
                    };
                    auto csn_validation_worker = std::make_shared<daemon::NotifyDrainWorker>(
                        csn_drain_step, "csn-validate");
                    csn_drain_worker_ = csn_validation_worker;

                    p2p_service->OnUtxoBlock = [stateless_node, chainstate_service, block_relay,
                                                 block_download_for_csn, parallel_download_for_csn,
                                                 pending_blocks, reorg_state, header_chain_for_csn,
                                                 p2p_service_for_csn, frontier_refresh_height,
                                                 next_validate_height, buffer_mutex,
                                                 pending_count_for_scheduler, retry_counts,
                                                 csn_reorg_reset_to, csn_validation_worker,
                                                 csn_consume_reorg_reset_locked](
                        const std::string& peer_addr,
                        const ::P2PMessage& msg
                    ) {
                        auto decoded=DecodeUtreexoBlockPayload(msg.payload);
                        if(!decoded) {
                            g_logger.error("[CSN] Invalid utxoblk transport frame from " + peer_addr);
                            return;
                        }
                        std::optional<Block> block_value;
                        try { block_value=Block::Deserialize(decoded->block_bytes); }
                        catch(const std::exception& e) {
                            g_logger.error("[CSN] Failed to decode block body in utxoblk from " + peer_addr + ": " + e.what());
                            return;
                        }
                        if(!block_value || block_value->GetHash()!=decoded->hash) {
                            g_logger.error("[CSN] Invalid block body in utxoblk from " + peer_addr);
                            return;
                        }
                        auto& block=*block_value;
                        const auto& block_hash=decoded->hash;
                        const auto block_height=decoded->height;
                        const auto& root_after=decoded->root_after;
                        consensus::BlockUtreexoData proof_data;
                        std::optional<consensus::UtreexoTransitionProof> transition_proof;
                        try {
                            if(!decoded->batch_proof.empty())
                                proof_data=consensus::BlockUtreexoData::deserialize(decoded->batch_proof);
                            if(!decoded->transition_proof.empty())
                                transition_proof=consensus::UtreexoTransitionProof::deserialize(decoded->transition_proof);
                        } catch(const std::exception& e) {
                            g_logger.error("[CSN] Failed to decode utxoblk proof from " + peer_addr + ": " + e.what());
                            return;
                        }

                        // Build UtreexoProofMessage for StatelessNode validation API
                        UtreexoProofMessage proof_msg;
                        proof_msg.block_hash = block_hash;
                        proof_msg.block_height = block_height;
                        proof_msg.accumulator_root_before = proof_data.accumulator_root_before;
                        proof_msg.accumulator_root_after = root_after;
                        proof_msg.proof_data = proof_data;

                        
                        
                        if (chainstate_service->QueueReplayMetadataResponse(
                                peer_addr, block.GetHash(), block_height, proof_data, root_after)) return;

                        // --- Thread-safe buffer + drain under lock ---
                        std::lock_guard<std::mutex> lock(*buffer_mutex);

                        // A new competing branch can start immediately after ABC
                        // committed the previous one, before the validation worker
                        // gets another drain turn. Consume the reset here so this
                        // incoming block is classified into a fresh plan rather than
                        // buffered into the completed plan and subsequently erased.
                        csn_consume_reorg_reset_locked();

                        // #384: reconcile the forward-validate cursor to the active
                        // chain tip BEFORE any cursor-dependent routing below
                        // (backfill-below-cursor, competing-reorg, too-far-ahead
                        // window). The cursor inits to 1 at wiring time and is
                        // otherwise only advanced by the drain worker AFTER a block
                        // buffers+Notify()s — but the too-far-ahead guard rejects
                        // everything first, so a node that restarts mid-backfill
                        // (no low block left to bootstrap the sync) rejects every
                        // requested block forever ("too far ahead of cursor 1",
                        // DineroDPI phone 2026-07-07). Active-tip blocks are already
                        // connected/validated, so tracking active_tip+1 is correct
                        // and makes pre-base backfill bodies route to the store lane.
                        if (const auto* csn_active_tip = chainstate_service->GetActiveTip()) {
                            const uint32_t reconciled = consensus::ReconcileCsnCursorToTip(
                                *next_validate_height, csn_active_tip->height);
                            if (reconciled != *next_validate_height) {
                                g_logger.info("[CSN] Cursor reconciled to active tip: " +
                                              std::to_string(*next_validate_height) + " -> " +
                                              std::to_string(reconciled) + " (#384)");
                                *next_validate_height = reconciled;
                            }
                        }



	                                                pending_count_for_scheduler->store(pending_blocks->size(), std::memory_order_relaxed);

                        std::optional<uint256> expected_hash_at_height;
                        if (block_download_for_csn) {
                            uint256 expected_hash;
                            if (block_download_for_csn->GetExpectedHashAtHeight(block_height, expected_hash)) {
                                expected_hash_at_height = expected_hash;
                            }
                        }

                        // Validate block hash against expected header chain hash (anti-poisoning)
                        if (expected_hash_at_height.has_value() &&
                            block_hash != expected_hash_at_height.value()) {
                            g_logger.error("[CSN] Block at height " + std::to_string(block_height) +
                                          " has wrong hash (expected " +
                                          expected_hash_at_height->GetHex().substr(0, 16) +
                                          "..., got " + block_hash.GetHex().substr(0, 16) + "...)");
                            return;
                        }

                        // Competing-branch reorg: a best-header-hash block below
                        // the current validation cursor that is NOT on the active
                        // chain belongs to a heavier competing branch.
                        //
                        // ActivateBestChain-owned reorg (docs/design/
                        // csn-stateless-reorg-convergence.md): the CSN worker must
                        // NOT rewind/replay the canonical shared forest for these —
                        // doing so double-manages the forest against ABC's own
                        // reorg path and thrashes (rewind → validate → the ABC
                        // reorg re-applies → repeat). Instead, STORE the block so
                        // ActivateBestChain can import it as a candidate and, once
                        // the full branch outweighs the active tip, perform the sole
                        // canonical disconnect/replay/bookkeeping. The scheduler's
                        // assembly barrier downloads the rest of the branch. The
                        // worker realigns its cursor afterward via the ABC reorg
                        // reset signal (ConsumeCSNReorgResetHeight, consumed above).
                        bool competing_reorg_block = false;
                        bool starts_competing_reorg = false;
                        if (expected_hash_at_height.has_value() &&
                            block_hash == expected_hash_at_height.value() &&
                            (!block_download_for_csn ||
                             !block_download_for_csn->IsBlockConnected(block_hash))) {
                            uint256 active_hash_at_height;
                            if (consensus::GetActiveChainHashAtHeight(
                                    chainstate_service->GetActiveTip(),
                                    block_height,
                                    active_hash_at_height) &&
                                active_hash_at_height != block_hash) {
                                competing_reorg_block = true;
                                starts_competing_reorg = !reorg_state->active;
                            } else if (reorg_state->active &&
                                       block_height > reorg_state->fork_height) {
                                // Descendants above the old active tip have no active
                                // hash to compare. Once a hash-anchored reorg plan is
                                // open, matching best-header descendants belong to it.
                                competing_reorg_block = true;
                            }
                        }

                        if (competing_reorg_block) {
                            if (starts_competing_reorg) {
                                const CBlockIndex* active_tip = chainstate_service->GetActiveTip();
                                uint32_t fork_height = active_tip && active_tip->height >= 0
                                    ? std::min<uint32_t>(
                                          static_cast<uint32_t>(active_tip->height),
                                          block_height > 0 ? block_height - 1 : 0)
                                    : 0;
                                uint256 active_hash;
                                while (fork_height > 0) {
                                    // #441: copy under the selector's lock.
                                    consensus::HeaderIndexEntry best_at_height{};
                                    const bool have_at_height =
                                        header_chain_for_csn &&
                                        header_chain_for_csn->GetHeaderAtHeightCopy(
                                            fork_height, best_at_height);
                                    if (have_at_height &&
                                        consensus::GetActiveChainHashAtHeight(
                                            active_tip, fork_height, active_hash) &&
                                        active_hash == best_at_height.hash) {
                                        break;
                                    }
                                    --fork_height;
                                }
                                if (!consensus::GetActiveChainHashAtHeight(
                                        active_tip, fork_height, active_hash)) {
                                    g_logger.error("[CSN-ReorgPlan] Cannot anchor competing branch");
                                    return;
                                }
                                reorg_state->Reset();
                                reorg_state->active = true;
                                reorg_state->fork_height = fork_height;
                                reorg_state->fork_hash = active_hash;
                                reorg_state->next_height = fork_height + 1;
                                g_logger.info("[CSN-ReorgPlan] Opened plan at fork height " +
                                              std::to_string(fork_height));
                            }

                            FilePosition stored_pos;
                            if (!block_download_for_csn ||
                                !block_download_for_csn->OnBlockReceived(block, &stored_pos)) {
                                g_logger.error("[CSN-ReorgPlan] Failed to store competing block at height " +
                                               std::to_string(block_height));
                                return;
                            }
                            if (parallel_download_for_csn) {
                                parallel_download_for_csn->notifyBlockReceived(block_hash);
                            }
                            reorg_state->pending[block_height] = PendingUtxoBlock{
                                std::move(block), std::move(proof_msg), peer_addr,
                                std::move(transition_proof), msg.source_session, stored_pos
                            };
                            pending_count_for_scheduler->store(
                                pending_blocks->size() + reorg_state->pending.size(),
                                std::memory_order_relaxed);
                            csn_validation_worker->Notify();
                            g_logger.info("[CSN-ReorgPlan] Buffered competing block at height " +
                                          std::to_string(block_height));
                            return;
                        }

                        // Below-cursor utxoblks are EITHER expected AssumeUTXO backfill
                        // bodies OR stale duplicates of already-validated forward heights.
                        // #375: offer them to the scheduler's store-only backfill path
                        // FIRST — the pre-#375 guard dropped both classes here, which
                        // silently discarded 100% of backfill bodies (DineroTX e2e run:
                        // completed frozen at 0/52287 while the fleet served correctly).
                        if (block_height < *next_validate_height && !competing_reorg_block) {
                            if (block_download_for_csn &&
                                block_download_for_csn->OnBackfillBodyReceived(block)) {
                                return;  // consumed as backfill; forward cursor untouched
                            }
                            // Not an expected backfill body → genuine stale duplicate.
                            // info (was debug): 52k invisible discards hid #375 for weeks.
                            g_logger.info("[CSN] Ignoring stale utxoblk at height " +
                                          std::to_string(block_height) + " (cursor=" +
                                          std::to_string(*next_validate_height) + ")");
                            return;
                        }

                        // ── Hardening: reject blocks absurdly far ahead of cursor ──
                        constexpr uint32_t MAX_PENDING_WINDOW = 256;
                        if (block_height > *next_validate_height + MAX_PENDING_WINDOW) {
                            g_logger.warning("[CSN] Rejected block at height " +
                                            std::to_string(block_height) + " — too far ahead of cursor " +
                                            std::to_string(*next_validate_height));
                            return;
                        }
                        // Prune stale buffered entries below cursor so replayed or duplicate
                        // responses cannot accumulate indefinitely in pending_blocks.
                        if (!pending_blocks->empty()) {
                            size_t stale_pruned = 0;
                            auto stale_it = pending_blocks->begin();
                            while (stale_it != pending_blocks->end() &&
                                   stale_it->first < *next_validate_height) {
                                stale_it = pending_blocks->erase(stale_it);
                                stale_pruned++;
                            }
                            if (stale_pruned > 0) {
                                g_logger.warning("[CSN] Pruned " + std::to_string(stale_pruned) +
                                                " stale pending block(s) below cursor " +
                                                std::to_string(*next_validate_height));
                            }
                            pending_count_for_scheduler->store(
                                pending_blocks->size(), std::memory_order_relaxed);
                        }
                        // NOTE: No buffer size drop. Received blocks are always inserted.
                        // Scheduler liveness is enforced inside BlockDownloadScheduler::Tick()
                        // (backpressure clamp keeps one request slot available), so we should
                        // not suppress Tick() here based on pending window saturation.

                        // Reject duplicate heights already in the buffer
                        if (pending_blocks->count(block_height)) {
                            g_logger.debug("[CSN] Duplicate utxoblk at height " +
                                          std::to_string(block_height) + ", ignoring");
                            return;
                        }

                        // Notify scheduler: download completed (frees in-flight slot)
                        if (block_download_for_csn &&
                            !block_download_for_csn->OnBlockReceived(block)) {
                            g_logger.warning("[CSN] Rejected unbound body before proof buffering at height " +
                                             std::to_string(block_height));
                            block_download_for_csn->ReRequestBlock(block_hash);
                            return;
                        }
                        if (parallel_download_for_csn) {
                            parallel_download_for_csn->notifyBlockReceived(block_hash);
                        }

                        // Buffer block+proof for ordered validation
                        (*pending_blocks)[block_height] = PendingUtxoBlock{
                            std::move(block), std::move(proof_msg), peer_addr,
                            std::move(transition_proof), msg.source_session, {}
                        };
                        pending_count_for_scheduler->store(
                            pending_blocks->size(), std::memory_order_relaxed);

                        // Runtime invariant: buffer + inflight must never exceed max_window
                        if (block_download_for_csn) {
                            uint32_t dbg_max = block_download_for_csn->GetMaxInFlight();
                            size_t dbg_total = pending_blocks->size() + block_download_for_csn->GetInFlightCount();
                            if (dbg_total > dbg_max + 1) {
                                g_logger.error("[CSN] INVARIANT: pending(" +
                                              std::to_string(pending_blocks->size()) +
                                              ") + inflight(" +
                                              std::to_string(block_download_for_csn->GetInFlightCount()) +
                                              ") > max_window(" + std::to_string(dbg_max) + ") + 1");
                            }
                        }

                        // #377: hand ordered validation to the dedicated worker. The
                        // dispatch thread returns to the socket immediately — this is
                        // what keeps peer Recv-Qs drained (DineroTX: ~6/min ingest vs
                        // ~900/min served with validation inline on this thread).
                        csn_validation_worker->Notify();
                        pending_count_for_scheduler->store(
                            pending_blocks->size(), std::memory_order_relaxed);

                        // Always tick after processing. Tick() applies external backpressure
                        // and keeps one request slot alive for gap recovery.
                        if (block_download_for_csn) {
                            uint32_t max_window = block_download_for_csn->GetMaxInFlight();
                            size_t pending_count = pending_blocks->size();
                            size_t inflight_count = block_download_for_csn->GetInFlightCount();
                            size_t total_outstanding = pending_count + inflight_count;
                            block_download_for_csn->Tick();
                            g_logger.debug("[CSN-IBD] pending=" + std::to_string(pending_count) +
                                          " inflight=" + std::to_string(inflight_count) +
                                          " total=" + std::to_string(total_outstanding) +
                                          " max=" + std::to_string(max_window) +
                                          " next_validate=" + std::to_string(*next_validate_height));
                        }
                    };

                    std::cout << "[DaemonApp] ✅ OnUtxoBlock handler wired for CSN (Phase P.3, windowed IBD)" << std::endl;

                    // ================================================================
                    // Phase #4: Wire OnUtxoTx handler (CSN receives tx + proofs)
                    // ================================================================
                    if (ctx_.tx_relay) {
                        auto tx_relay_for_utxotx = ctx_.tx_relay;
                        auto mempool_for_utxotx = std::dynamic_pointer_cast<MempoolService>(ctx_.mempool);

                        p2p_service->OnUtxoTx = [chainstate_service, tx_relay_for_utxotx, mempool_for_utxotx](
                            const std::string& peer_addr, const ::P2PMessage& msg) {
                            try {
                                const auto decoded = UtreexoTransactionPayload::Decode(
                                    msg.payload, RelayTransactionReadMode::AvailableFamilies);
                                const auto txid = decoded.Body().GetTxid().AsUint256();
                                if(decoded.Body().IsOrchard()) {
                                    const auto result=mempool_for_utxotx->SubmitProofBody(decoded,TxOrigin::P2P);
                                    if(result.accepted())tx_relay_for_utxotx->AnnounceTx(txid);
                                    else g_logger.warning("[CSN-TX] Orchard proof admission refused: "+result.message);
                                    tx_relay_for_utxotx->CompleteRefresh(txid);
                                    return;
                                }
                                std::unique_ptr<MempoolService::PoolUse> pool_use;
                                bool existing = false;
                                bool published = false;
                                bool proof_valid = false;
                                // Called only under selected-chain ownership. Avoid the
                                // worker's mutable StatelessNode stump/height caches.
                                auto verify_selected = [&]() -> std::optional<VerifiedUtreexoTransaction> {
                                    const auto* tip = chainstate_service->GetActiveTip();
                                    auto* coins = chainstate_service->GetConsensusUTXOSet();
                                    auto* db = chainstate_service->GetChainDB();
                                    if (!tip || !coins || !db) return std::nullopt;
                                    const auto durable = db->getTip();
                                    if (!durable.ok() || durable->height < 0 ||
                                        durable->hash != tip->hash || uint32_t(durable->height) != tip->height ||
                                        coins->GetBestBlock() != tip->hash || coins->GetHeight() != tip->height)
                                        return std::nullopt;
                                    auto forest_owner = coins->LockForestShared();
                                    const auto stump = consensus::UtreexoStump::fromForest(coins->GetForest());
                                    return decoded.VerifyInputs(stump,tip->height);
                                };
                                {
                                    auto selected = chainstate_service->AcquireBlockIngressActivationLock();
                                    pool_use = MempoolService::AcquirePoolUse(mempool_for_utxotx);
                                    const auto verified = verify_selected();
                                    proof_valid = verified.has_value();
                                    if (verified) {
                                        existing = pool_use->Pool().getMempoolEntry(txid).has_value();
                                        if (existing) published = pool_use->Pool().publishProofPayload(*verified);
                                    }
                                }
                                bool admitted = false;
                                if (proof_valid && !existing) {
                                    // Canonical admission owns signatures/policy and its
                                    // callbacks. Orchard remains unavailable in SubmitBody.
                                    const auto result = mempool_for_utxotx->SubmitBody(decoded.Body(),TxOrigin::P2P);
                                    admitted = result.accepted();
                                    if (admitted) {
                                        // Admission may span a tip change. Revalidate the
                                        // complete snapshot before attaching its proof cache.
                                        auto selected = chainstate_service->AcquireBlockIngressActivationLock();
                                        const auto verified = verify_selected();
                                        if (verified) published = pool_use->Pool().publishProofPayload(*verified);
                                    } else {
                                        g_logger.warning("[CSN-TX] Mempool rejection: " +
                                            std::string(TxRejectCodeToString(result.code)) + ": " + result.message);
                                    }
                                }
                                // No selected-chain, forest or pool lock survives into
                                // relay callbacks; the service operation remains pinned.
                                if (published) {
                                    tx_relay_for_utxotx->CompleteRefresh(txid);
                                    tx_relay_for_utxotx->RecordBridgeResponse(peer_addr);
                                    if (admitted) tx_relay_for_utxotx->AnnounceTx(txid);
                                    g_logger.info("[CSN-TX] Published complete proof payload for " +
                                        txid.GetHex().substr(0,16) + " from " + peer_addr);
                                } else {
                                    tx_relay_for_utxotx->CompleteRefresh(txid);
                                    g_logger.warning("[CSN-TX] Proof payload was not published for " +
                                        txid.GetHex().substr(0,16));
                                }
                            } catch (const std::exception& error) {
                                // A post-publication callback failure does not undo an
                                // admitted body or its already published proof payload.
                                g_logger.warning(std::string("[CSN-TX] Receive operation refused or callback failed: ") + error.what());
                            }
                        };

                        // Phase #4: Enable CSN mode for getdata(MSG_UTREEXO_TX)
                        tx_relay_for_utxotx->SetCsnMode(true);
                        std::cout << "[DaemonApp] ✅ Phase #4 OnUtxoTx + CSN mode wired" << std::endl;
                    }
                }
            }

            // NOTE: OnGetHeaders still routes to ChainstateService (for responding to header requests)
            p2p_service->OnGetHeaders = [chainstate_service](const std::string& peer_addr, const ::P2PMessage& msg) {
                chainstate_service->OnGetHeaders(peer_addr, msg);
            };
        }
    }

    // Phase N: Wire Phase N components to P2PService callbacks
    if (ctx_.header_sync && ctx_.block_download && ctx_.p2p) {
        auto p2p_service = std::dynamic_pointer_cast<P2PService>(ctx_.p2p);
        if (p2p_service) {
            std::cout << "[DaemonApp] Wiring Phase N components to P2PService..." << std::endl;

            // Wire OnHeaders: Route incoming headers to HeaderSyncP2P
            // Phase N.3 Fix: Added truncation handling for batched header sync
            auto block_download_ptr = ctx_.block_download;
            auto header_chain_ptr = ctx_.header_chain;
            auto chainstate_ptr = ctx_.chainstate;
            auto p2p_weak = std::weak_ptr<P2PService>(p2p_service);  // Capture weak to avoid cycle
            // A valid header proves this peer knows that exact height even when
            // another path receives/activates its body. Publish before body
            // processing; never substitute the selector's global best height.
            auto record_block_header = [header_sync = ctx_.header_sync, p2p_weak](
                    const std::string& peer_addr, const BlockHeader& header) {
                const auto height = header_sync->ObserveBlockHeader(header);
                if (height) {
                    if (auto p2p = p2p_weak.lock()) {
                        p2p->get().update_peer_synced_headers(peer_addr, *height);
                    }
                }
            };
            constexpr size_t MAX_HEADERS_PER_MSG = 2000;  // Bitcoin standard
            auto stateless_cmpct_refresh_times =
                std::make_shared<std::unordered_map<std::string, std::chrono::steady_clock::time_point>>();
            auto stateless_cmpct_refresh_retry_armed =
                std::make_shared<std::unordered_set<std::string>>();
            auto stateless_cmpct_refresh_mutex = std::make_shared<std::mutex>();
            auto header_recovery_attempts =
                std::make_shared<std::unordered_map<std::string, int>>();
            auto header_recovery_mutex = std::make_shared<std::mutex>();

            p2p_service->OnHeaders = [header_sync = ctx_.header_sync, block_download_ptr, header_chain_ptr,
                                      chainstate_ptr, p2p_weak, stateless_cmpct_refresh_times,
                                      stateless_cmpct_refresh_retry_armed, stateless_cmpct_refresh_mutex,
                                      header_recovery_attempts, header_recovery_mutex](
                const std::string& peer_addr,
                const ::P2PMessage& msg
            ) {
                try {
                    // Parse headers from P2P message
                    std::vector<BlockHeader> headers = daemon::ParseHeadersPayload(msg.payload);
                    const auto has_min_work = [&] {
                        const auto& min_work_hex = dinero::Params().nMinimumChainWork;
                        if (!header_chain_ptr || min_work_hex.empty()) return true;
                        // #441: copy under the selector's lock.
                        consensus::HeaderIndexEntry best{};
                        return header_chain_ptr->GetBestHeaderCopy(best) &&
                               dinero::CompareChainwork(best.chainwork.GetHex(), min_work_hex) >= 0;
                    };

                    if (headers.empty()) {
                        header_sync->ProcessHeaders(GetPeerID(peer_addr), headers);
                        if (chainstate_ptr && has_min_work()) chainstate_ptr->NoteHeadersComplete();
                        g_logger.info("[Phase N] Empty headers from " + peer_addr + " — peer at same tip, headers sync complete");
                        // Empty headers means peer has nothing new — we ARE synchronized.
                        // Signal OnHeadersProcessed so the IBD guard in OnInv unblocks
                        // and inv-based block relay can proceed.
                        {
                            std::lock_guard<std::mutex> lock(*stateless_cmpct_refresh_mutex);
                            stateless_cmpct_refresh_times->erase(peer_addr);
                            stateless_cmpct_refresh_retry_armed->insert(peer_addr);
                        }
                        if (block_download_ptr) {
                            block_download_ptr->OnHeadersProcessed();
                            block_download_ptr->Tick();  // Start downloading any queued blocks
                        }
                        return;
                    }

                    g_logger.info("[Phase N.3] Received " + std::to_string(headers.size()) +
                                 " headers from " + peer_addr);

                    // Convert peer address to ID
                    uint64_t peer_id = GetPeerID(peer_addr);

                    // Route through the canonical header-sync owner. It inserts
                    // into HeaderChainSelector exactly once and owns any next
                    // getheaders continuation.
                    const auto process_result = header_sync->ProcessHeaders(peer_id, headers);
                    const bool success = process_result.accepted;

                    if (success) {
                        // Clear recovery counter on success — peer is healthy
                        {
                            std::lock_guard<std::mutex> lock(*header_recovery_mutex);
                            header_recovery_attempts->erase(peer_addr);
                        }

                        const int added = static_cast<int>(process_result.inserted);
                        g_logger.info("[Phase N] Header batch peer=" + peer_addr +
                                      " received=" + std::to_string(headers.size()) +
                                      " inserted=" + std::to_string(process_result.inserted) +
                                      " duplicates=" + std::to_string(process_result.duplicates) +
                                      " continuation=" +
                                      std::string(process_result.request_more ? "yes" : "no"));

                        if (chainstate_ptr && added > 0) {
                            chainstate_ptr->RecordHeaderAnnouncements(peer_addr, headers);
                        }

                        // #738 follow-up (audit 2026-09-14, HIGH-1): feed the
                        // stale-tip clock only when this message taught us
                        // something. The empty/duplicate reply to our own
                        // recovery probe must not reset it, or the probe cadence
                        // collapses from the 60 s interval to the 600 s threshold.
                        if (dinero::daemon::headersMessageResetsStaleClock(process_result.inserted)) {
                            if (auto p2p_for_clock = p2p_weak.lock()) {
                                p2p_for_clock->NotePeerHeadersLearned();
                            }
                        }

                        if (process_result.accepted_height) {
                            if (auto p2p_locked = p2p_weak.lock()) {
                                p2p_locked->get().update_peer_synced_headers(
                                    peer_addr, *process_result.accepted_height);
                            }
                        }

                        // 4d-1: minimum-chainwork gate (anti low-work-chain DoS / anti-eclipse
                        // during IBD). Only download/activate blocks once the best HEADER chain
                        // proves cumulative work >= nMinimumChainWork. Gated on the header
                        // chain's TOTAL work (not per-block), so the real chain's early
                        // sub-threshold blocks still connect once its tip qualifies; a forged or
                        // flood low-work header chain — which cannot reach the threshold without
                        // real hashpower now that PoW+ASERT are enforced on headers — never
                        // triggers block download or activation. Headers are still accepted and
                        // stored above to BUILD the chain. Restart-safe: a synced node's best
                        // header == active tip, so the activation trigger below doesn't fire, and
                        // startup activation goes through ActivateBestChain directly (ungated).
                        const bool header_chain_has_min_work = has_min_work();
                        if (!header_chain_has_min_work) {
                            g_logger.info("[4d-1] best header chainwork below nMinimumChainWork "
                                          "— deferring block download/activation (IBD anti-DoS)");
                        }
                        if (chainstate_ptr && header_chain_has_min_work && !process_result.request_more &&
                            headers.size() < MAX_HEADERS_PER_MSG) {
                            chainstate_ptr->NoteHeadersComplete();
                        }

                        // FIX 2 (issue #186): if a snapshot bootstrap is pending,
                        // defer block download until the snapshot loads (or the
                        // give-up fallback fires). Drive the deferred load here —
                        // headers were just processed, so the base block may now
                        // be on the header chain. While pending, blocks must NOT
                        // download from genesis (else the UTXO fills and the load
                        // is refused). No-op for the fleet (no assumeutxo_snapshot).
                        bool snapshot_bootstrap_pending = false;
                        if (chainstate_ptr) {
                            chainstate_ptr->TryDeferredSnapshotBootstrap();
                            snapshot_bootstrap_pending = chainstate_ptr->IsSnapshotBootstrapPending();
                        }
                        // The scheduler defers centrally via its SetDeferCheck
                        // predicate (covers every Tick() call site), so blocks
                        // never download while a bootstrap is pending. This local
                        // gate just avoids the redundant header-path Tick.
                        const bool can_download_blocks =
                            header_chain_has_min_work && !snapshot_bootstrap_pending;

                        // Always refresh the block scheduler when we accepted new headers.
                        // This keeps block queueing live across long truncated header batches.
                        if (can_download_blocks && block_download_ptr && added > 0) {
                            block_download_ptr->OnHeadersProcessed();
                            consensus::HeaderIndexEntry accepted_best{};
                            if (header_chain_ptr->GetBestHeaderCopy(accepted_best)) {
                                block_download_ptr->NotifyBestHeaderAccepted(
                                    accepted_best.hash, accepted_best.height, peer_addr);
                            }
                            block_download_ptr->Tick();
                            g_logger.info("[Phase N.3] Block download scheduler refreshed after header batch");
                        }

                        // P1 reorg fix: Trigger fork detection when new headers extend
                        // the best chain past our active tip. ActivateBestChain will detect
                        // the better header chain and call RequestBlocks() for missing bodies.
                        // Gate avoids thrash during bulk header batches.
                        if (can_download_blocks && chainstate_ptr && header_chain_ptr) {
                            // #441: copy under the selector's lock.
                            consensus::HeaderIndexEntry best_copy{};
                            const bool have_best = header_chain_ptr->GetBestHeaderCopy(best_copy);
                            auto* active = chainstate_ptr->GetActiveTip();
                            if (have_best && active && best_copy.height > active->height) {
                                g_logger.info("[P1] Headers reveal better chain (header=" +
                                             std::to_string(best_copy.height) + " > active=" +
                                             std::to_string(active->height) +
                                             ") — triggering ActivateBestChain");
                                chainstate_ptr->ActivateBestChain();
                            }
                        }

                        if (headers.size() < MAX_HEADERS_PER_MSG) {
                            // Partial batch — peer may be at its tip.
                            g_logger.info("[Phase N.3] Headers partial batch from " + peer_addr +
                                         " (received " + std::to_string(headers.size()) + ")");
                        }
                    } else {
                        // Phase N.5: recovery retries through the same serialized
                        // best-header request path. It must not fall back to the
                        // lower active-chain locator that caused the DineroUS loop.

                        // Fix 3: Rate-limit recovery attempts per peer (max 5)
                        int attempts = 0;
                        {
                            std::lock_guard<std::mutex> lock(*header_recovery_mutex);
                            attempts = ++(*header_recovery_attempts)[peer_addr];
                        }

                        // Diagnostic logging (peer, missing prev, locator info, attempt count)
                        std::string first_prev_hex = !headers.empty()
                            ? headers.front().prev_block_hash.GetHex().substr(0, 16) + "..."
                            : "N/A";
                        std::string local_tip_hex = "unknown";
                        std::string local_height_str = "unknown";

                        auto chainstate_service = chainstate_ptr
                            ? std::dynamic_pointer_cast<ChainstateService>(chainstate_ptr)
                            : nullptr;

                        if (chainstate_service && chainstate_service->GetChainDB()) {
                            auto tip_result = chainstate_service->GetChainDB()->getTip();
                            if (tip_result.status() == Status::Ok) {
                                local_tip_hex = tip_result.value().hash.GetHex().substr(0, 16) + "...";
                                local_height_str = std::to_string(tip_result.value().height);
                            }
                        }

                        g_logger.warning("[Phase N.5] Header rejection: peer=" + peer_addr +
                                         " first_prev=" + first_prev_hex +
                                         " local_tip=" + local_tip_hex +
                                         " local_height=" + local_height_str +
                                         " recovery_attempt=" + std::to_string(attempts));

                        constexpr int kMaxRecoveryAttempts = 5;
                        if (attempts >= kMaxRecoveryAttempts) {
                            // Locator includes genesis and peer still can't connect → incompatible.
                            // Mark as misbehaving so peer selection immediately switches away.
                            g_logger.error("[Phase N.5] Peer " + peer_addr +
                                           " incompatible after " + std::to_string(kMaxRecoveryAttempts) +
                                           " recovery attempts — giving up");
                            if (header_sync && header_sync->GetSyncManager()) {
                                header_sync->GetSyncManager()->MarkPeerMisbehaving(peer_id);
                            }
                            {
                                std::lock_guard<std::mutex> lock(*header_recovery_mutex);
                                header_recovery_attempts->erase(peer_addr);
                            }
                            return;
                        }

                        auto p2p_locked = p2p_weak.lock();
                        if (!p2p_locked ||
                            !p2p_locked->RequestHeaders(
                                peer_addr, consensus::HeaderRequestMode::REFRESH,
                                "header-rejection-recovery")) {
                            g_logger.warning("[Phase N.5] Recovery getheaders not sent for " +
                                             peer_addr +
                                             " (peer ineligible, another request owns the flight,"
                                             " or transport failure)");
                        }
                    }
                } catch (const std::exception& e) {
                    g_logger.error("[Phase N] Error processing headers from " + peer_addr + ": " + e.what());
                }
            };

            // Phase G.2: Wire OnNewBlock to process blocks and relay
            if (ctx_.block_relay) {
                auto block_relay = ctx_.block_relay;
                auto chainstate = ctx_.chainstate;
                auto block_download = ctx_.block_download;
                auto header_chain = ctx_.header_chain;
                auto prune_service = ctx_.prune;  // Phase 34.8: Capture prune service

                p2p_service->OnNewBlock = [block_relay, chainstate, block_download, header_chain, prune_service, p2p_service, record_block_header](
                    const std::string& peer_addr,
                    const ::P2PMessage& msg
                ) {
                    try {
                        // DEBUG: Entry point
                        std::cout << "[P2P-DEBUG] >>> OnNewBlock ENTRY from " << peer_addr
                                  << " payload=" << msg.payload.size() << " bytes" << std::endl;

                        // Select the family from a checked parent/header height before
                        // the historical decoder can consume a typed envelope.
                        const auto family=ClassifyNetworkBlock(msg.payload);
                        if (family.family==NetworkBlockFamily::Unavailable) return;
                        if (family.family==NetworkBlockFamily::Orchard) {
                            const auto result=ReceiveOrchardNetworkBlock(peer_addr,msg.payload,GetConfig().utreexo_stateless);
                            if (result!=OrchardNetworkDisposition::Refused)
                                record_block_header(peer_addr,family.header);
                            if (result==OrchardNetworkDisposition::Connected && prune_service) {
                                try { prune_service->triggerPruneIfNeeded(); } catch (...) {}
                            }
                            return;
                        }

                        // Deserialize block from P2P message
                        Block block = DeserializeBlockFromP2PMessage(msg);

                        const bool stateless_mode = GetConfig().utreexo_stateless;

                        // DEBUG: Show deserialized block info + source classification
                        uint256 block_hash_raw = block.GetHash();
                        std::string block_hash = block_hash_raw.GetHex();
                        // Atomic check: is this block in-flight OR expected by the scheduler?
                        // Uses a single mutex acquisition to avoid TOCTOU races when
                        // ScanForMissingBlocks clears and rebuilds in_flight_blocks_.
                        bool is_known = block_download && block_download->IsBlockKnown(block_hash_raw);
                        bool is_in_flight = is_known;  // conservative: treat known as in-flight for routing
                        bool relay_in_flight = block_relay && block_relay->IsBlockDownloadInFlight(block_hash_raw);
                        const char* source =
                            is_known ? "REQUESTED" :
                            (relay_in_flight ? "RELAY-REQUESTED" : "UNSOLICITED");
                        std::cout << "[P2P-DEBUG] Block deserialized: hash=" << block_hash.substr(0, 16) << "..."
                                  << " prev=" << block.header.prev_block_hash.GetHex().substr(0, 16) << "..."
                                  << " txs=" << block.vtx.size()
                                  << " source=" << source << std::endl;

                        // In CSN/stateless mode, canonical ingestion must flow through
                        // utxoblk so the validated proof payload is persisted with the
                        // block before ChainDB acceptance. A raw "block" message never
                        // carries Block.utreexo, so accepting it here would poison
                        // completed_blocks_/ChainDB with proof-less bodies and cause
                        // later ConnectTip() replays to fail with missing-utreexo-data.
                        if (stateless_mode) {
                            // Raw MSG_BLOCK bodies are requested ONLY for AssumeUTXO
                            // history backfill (archival bridges can't serve historical
                            // utreexo proofs, so backfill uses MSG_BLOCK — see the
                            // send-getdata callback). Route an EXPECTED backfill body
                            // into the store-only backfill path: it persists the raw
                            // body for the background validation worker to replay (which
                            // rebuilds the forest itself, so no proof is needed) and
                            // never touches the proof-bearing completed_blocks_/ChainDB
                            // tip path warned about above. OnBackfillBodyReceived is
                            // consume-if-expected, so a genuinely unsolicited raw block
                            // returns false and still falls through to the drop below.
                            if (block_download && block_download->OnBackfillBodyReceived(block)) {
                                return;
                            }
                            std::cout << "[P2P-DEBUG] Ignoring raw block message in stateless mode; awaiting utxoblk"
                                      << std::endl;
                            return;
                        }

                        // While the scheduler is syncing, allow:
                        // 1) blocks known to the consensus scheduler (in-flight or expected), or
                        // 2) blocks explicitly requested by BlockRelayManager relay scheduler.
                        // Drop everything else as truly unsolicited.
                        bool header_backlog_active = false;
                        if (header_chain && chainstate) {
                            // #441: copy under the selector's lock.
                            consensus::HeaderIndexEntry best_copy{};
                            const bool have_best = header_chain->GetBestHeaderCopy(best_copy);
                            const auto* active = chainstate->GetActiveTip();
                            header_backlog_active =
                                have_best && active && best_copy.height > active->height;
                        }
                        bool scheduler_syncing = block_download &&
                            (!block_download->IsFullySynchronized() || header_backlog_active);
                        if (scheduler_syncing && !is_known && !relay_in_flight) {
                            std::cout << "[P2P-DEBUG] DROPPING unsolicited block " << block_hash.substr(0, 16)
                                      << "... (scheduler still syncing)" << std::endl;
                            return;
                        }

                        record_block_header(peer_addr, block.header);

                        // Relay-requested blocks during sync should be routed through
                        // BlockRelayManager so relay scheduler bookkeeping stays coherent.
                        if (scheduler_syncing && relay_in_flight && !is_in_flight) {
                            std::cout << "[P2P-DEBUG] Routing relay-requested block through BlockRelayManager (sync in progress)" << std::endl;
                            block_relay->HandleBlock(peer_addr, block);

                            // Keep consensus scheduler tip hint aligned if chainstate advanced.
                            if (block_download && chainstate) {
                                if (auto* tip = chainstate->GetActiveTip()) {
                                    block_download->SetLocalTipHeight(static_cast<uint32_t>(tip->height));
                                }
                                block_download->Tick();
                            }

                            std::cout << "[P2P-DEBUG] <<< OnNewBlock EXIT success (relay path)" << std::endl;
                            return;
                        }

                        // Phase N.4: Notify scheduler that block was received (clears in_flight)
                        if (block_download) {
                            bool scheduler_accepted = block_download->OnBlockReceived(block);
                            if (scheduler_accepted) {
                                // Trigger next block download immediately
                                block_download->Tick();
                            }
                            // If scheduler doesn't recognize this block (inv-relayed, not
                            // from the scheduler's queue), fall through to ChainstateService.
                        }

                        // During IBD/catch-up, block connection is handled by the scheduler's
                        // TryConnectStoredBlocksLocked() drainer (called from Tick()).
                        // Do NOT send out-of-order blocks to ChainstateService here —
                        // they would always fail with missing-parent since the chain
                        // tip is far behind the download frontier.
                        //
                        // Post-sync (fully synchronized), process blocks immediately
                        // through ChainstateService for instant chain extension.
                        bool header_backlog_active_after_receive = false;
                        if (header_chain && chainstate) {
                            // #441: copy under the selector's lock.
                            consensus::HeaderIndexEntry best_copy{};
                            const bool have_best = header_chain->GetBestHeaderCopy(best_copy);
                            const auto* active = chainstate->GetActiveTip();
                            header_backlog_active_after_receive =
                                have_best && active && best_copy.height > active->height;
                        }
                        bool scheduler_syncing_after_receive = block_download &&
                            (!block_download->IsFullySynchronized() || header_backlog_active_after_receive);

                        // P1 reorg fix: Blocks explicitly requested by ActivateBestChain::RequestBlocks()
                        // are tracked in ChainstateService::in_flight_blocks_, NOT the scheduler's
                        // missing_blocks_ queue. Deferring them to the drain loop = dead end.
                        bool chainstate_requested = false;
                        if (scheduler_syncing_after_receive && chainstate) {
                            chainstate_requested = chainstate->IsBlockInFlight(block_hash);
                            if (chainstate_requested) {
                                std::cout << "[P1] Processing in-flight block " << block_hash.substr(0, 16)
                                          << "... immediately (bypassing scheduler defer)" << std::endl;
                            }
                        }

                        if (scheduler_syncing_after_receive && !chainstate_requested) {
                            std::cout << "[P1] Deferring block " << block_hash.substr(0, 16)
                                      << "... to scheduler (not in-flight)" << std::endl;
                        } else if (chainstate) {
                            std::cout << "[P2P-DEBUG] Processing through ChainstateService (post-IBD)..." << std::endl;
                            bool accepted = chainstate->ProcessIncomingBlock(block, peer_addr);
                            std::cout << "[P2P-DEBUG] ProcessIncomingBlock returned: " << (accepted ? "ACCEPTED" : "REJECTED") << std::endl;

                            // Keep consensus scheduler tip aligned after post-IBD block acceptance.
                            // Without this, local_tip_height_ goes stale while HeaderChainSelector
                            // advances, causing IsFullySynchronized() Gate 3 to permanently fail
                            // and all subsequent INV blocks to be dropped as "scheduler still syncing".
                            if (accepted && block_download && chainstate) {
                                if (auto* tip = chainstate->GetActiveTip()) {
                                    block_download->SetLocalTipHeight(static_cast<uint32_t>(tip->height));
                                }
                            }

                            if (accepted && p2p_service && chainstate && chainstate->GetChainDB()) {
                                auto height_result = chainstate->GetChainDB()->getBlockHeight(block_hash_raw);
                                if (height_result.status() == Status::Ok) {
                                    p2p_service->get().update_peer_synced_blocks(peer_addr, height_result.value());
                                }
                            }

                            // Phase 34.8: Trigger pruning after successful block acceptance
                            if (prune_service && accepted) {
                                prune_service->triggerPruneIfNeeded();
                            }
                        } else {
                            std::cout << "[P2P-DEBUG] ERROR: chainstate is null!" << std::endl;
                        }

                        // Route to BlockRelayManager for relay/peer bookkeeping only once
                        // scheduler synchronization has finished.
                        if (!scheduler_syncing_after_receive) {
                            block_relay->HandleBlock(peer_addr, block);
                        }
                        std::cout << "[P2P-DEBUG] <<< OnNewBlock EXIT success" << std::endl;

                    } catch (const std::exception& e) {
                        std::cout << "[P2P-DEBUG] <<< OnNewBlock EXCEPTION: " << e.what() << std::endl;
                        g_logger.error("[BlockRelay] Error processing block from " + peer_addr + ": " + e.what());
                    }
                };

                std::cout << "[DaemonApp] ✅ Phase G.2 OnNewBlock wired to ChainstateService + BlockRelayManager" << std::endl;

                const bool csn_mode_for_compact = GetConfig().utreexo_stateless;
                p2p_service->OnCompactBlock = [block_relay, csn_mode_for_compact, chainstate, p2p_service, record_block_header,
                                               stateless_cmpct_refresh_times,
                                               stateless_cmpct_refresh_retry_armed,
                                               stateless_cmpct_refresh_mutex](
                                                  const std::string& peer_addr,
                                                  const ::P2PMessage& msg) {
                    try {
                        if (csn_mode_for_compact) {
                            bool should_request_headers = false;
                            const auto now = std::chrono::steady_clock::now();
                            {
                                std::lock_guard<std::mutex> lock(*stateless_cmpct_refresh_mutex);
                                bool retry_armed =
                                    stateless_cmpct_refresh_retry_armed->erase(peer_addr) > 0;
                                auto& last_request = (*stateless_cmpct_refresh_times)[peer_addr];
                                if (retry_armed ||
                                    last_request.time_since_epoch().count() == 0 ||
                                    std::chrono::duration_cast<std::chrono::milliseconds>(now - last_request).count() >= 1000) {
                                    last_request = now;
                                    should_request_headers = true;
                                }
                            }

                            if (should_request_headers && p2p_service &&
                                p2p_service->RequestHeaders(
                                    peer_addr, consensus::HeaderRequestMode::REFRESH,
                                    "stateless-compact-block")) {
                                g_logger.info("[BlockRelay] Stateless cmpctblock hint from " + peer_addr +
                                              " — requested headers refresh");
                            } else {
                                g_logger.info("[BlockRelay] Stateless mode ignored cmpctblock from " +
                                              peer_addr + " (header refresh rate-limited)");
                            }
                            return;
                        }
                        CompactBlock compact = CompactBlock::Deserialize(msg.payload);
                        if (compact.GetTxCount() == 0) {
                            throw std::runtime_error("empty compact block payload");
                        }
                        record_block_header(peer_addr, compact.header);
                        // The short form lacks the proof section that every block has here,
                        // an empty one too. The inv asks for the whole block.
                        if (ClassifyNetworkBlock(msg.payload).family==NetworkBlockFamily::Orchard) return;
                        block_relay->HandleCompactBlock(peer_addr, compact);
                    } catch (const std::exception& e) {
                        g_logger.error("[BlockRelay] Error processing cmpctblock from " + peer_addr +
                                       ": " + e.what());
                    }
                };

                p2p_service->OnGetBlockTxn = [block_relay](const std::string& peer_addr,
                                                           const ::P2PMessage& msg) {
                    try {
                        BlockTransactionsRequest request = BlockTransactionsRequest::Deserialize(msg.payload);
                        if (request.block_hash.IsNull()) {
                            throw std::runtime_error("invalid getblocktxn payload");
                        }
                        block_relay->HandleGetBlockTxn(peer_addr, request);
                    } catch (const std::exception& e) {
                        g_logger.error("[BlockRelay] Error processing getblocktxn from " + peer_addr +
                                       ": " + e.what());
                    }
                };

                p2p_service->OnBlockTxn = [block_relay](const std::string& peer_addr,
                                                        const ::P2PMessage& msg) {
                    try {
                        BlockTransactions response = BlockTransactions::Deserialize(msg.payload);
                        if (response.block_hash.IsNull()) {
                            throw std::runtime_error("invalid blocktxn payload");
                        }
                        block_relay->HandleBlockTxn(peer_addr, response);
                    } catch (const std::exception& e) {
                        g_logger.error("[BlockRelay] Error processing blocktxn from " + peer_addr +
                                       ": " + e.what());
                    }
                };
            }

            // Phase G.3: Wire OnNewTx to TxRelayManager (minimal relay)
            if (ctx_.tx_relay) {
                auto tx_relay = ctx_.tx_relay;

                p2p_service->OnNewTx = [tx_relay](
                    const std::string& peer_addr,
                    const ::P2PMessage& msg
                ) {
                    try {
                        // Deserialize transaction from P2P message
                        auto tx = DeserializeTransactionFromP2PMessage(msg);

                        // Route to TxRelayManager
                        tx_relay->HandleTx(peer_addr, tx);

                    } catch (const std::exception& e) {
                        g_logger.error("[TxRelay] Error processing tx from " + peer_addr + ": " + e.what());
                    }
                };

                std::cout << "[DaemonApp] ✅ Phase G.3 OnNewTx wired to TxRelayManager" << std::endl;
            }

            // Phase G.2: Wire BlockRelayManager callbacks
            if (ctx_.block_relay) {
                auto block_relay = ctx_.block_relay;

                // Wire BlockRelayManager send callback (BlockRelay → P2P)
                block_relay->SetSendMessageCallback([p2p_service, chainstate](
                    const std::string& peer_address,
                    const std::string& command,
                    const std::vector<uint8_t>& payload
                ) {
                    ::P2PMessage msg;
                    msg.command = (command == "inv_all") ? "inv" : command;
                    msg.payload = payload;
                    msg.checksum = 0;  // P2PManager will calculate

                    if (peer_address.empty()) {
                        uint32_t local_tip_height = 0;
                        if (chainstate) {
                            // Copy selected state before any peer/network work.
                            auto selected = chainstate->AcquireBlockIngressActivationLock();
                            if (const auto* tip = chainstate->GetActiveTip()) {
                                local_tip_height = static_cast<uint32_t>(tip->height);
                            }
                        }

                        const auto peer_negotiated_compact = [](const auto& peer) {
                            return peer.compact_blocks_enabled &&
                                   peer.compact_blocks_announce &&
                                   peer.compact_blocks_version >= 1;
                        };

                        const auto peer_sync_height = [](const auto& peer) {
                            return std::max(
                                std::max(peer.synced_blocks, peer.synced_headers),
                                std::max(peer.best_known_height, peer.start_height));
                        };

                        constexpr uint32_t kCompactRelayLagAllowance = 2;
                        const auto peer_ready_for_compact = [&](const auto& peer) {
                            if (!peer_negotiated_compact(peer)) {
                                return false;
                            }
                            if (local_tip_height == 0) {
                                return true;
                            }

                            const uint32_t known_height = peer_sync_height(peer);
                            return known_height + kCompactRelayLagAllowance >= local_tip_height;
                        };

                        if (command == "cmpctblock") {
                            int sent = 0;
                            int deferred = 0;
                            for (const auto& peer : p2p_service->get().get_connected_peers()) {
                                if (!peer_ready_for_compact(peer)) {
                                    if (peer_negotiated_compact(peer)) {
                                        ++deferred;
                                    }
                                    continue;
                                }

                                // CRITICAL: relay-virtual peers use just `address` as their map key
                                // (no :port suffix) — see PeerInfo::to_string(). Without this branch,
                                // every block broadcast silently skips relay-virtual peers because
                                // the wrong key (with trailing :0) doesn't match connected_peers_.
                                const std::string peer_key = peer.via_relay.has_value()
                                    ? peer.address
                                    : peer.to_string();
                                // It gets the inv below, after all others.
                                if (p2p_service->get().send_would_wait(peer_key)) {
                                    ++deferred;
                                    continue;
                                }
                                if (p2p_service->get().send_to_peer(peer_key, msg)) {
                                    ++sent;
                                }
                            }
                            g_logger.info("[BlockRelay] Broadcast cmpctblock to " + std::to_string(sent) +
                                          " near-tip peer(s), deferred " + std::to_string(deferred) +
                                          " lagging or busy compact peer(s) to inv");
                            return;
                        }

                        // #738 follow-up (audit 2026-09-14, MEDIUM-3): test msg.command, not
                        // `command`. BlockRelayManager sends "inv_all" when no cmpctblock went
                        // out (CT-bearing block, compact serialization failure); the rename
                        // above maps it to "inv", but comparing the ORIGINAL name made
                        // inv_all fall through to BroadcastMessage(), whose async outbox
                        // drops under pressure — the one announcement path that must not.
                        if (msg.command == "inv") {
                            std::vector<std::string> peer_keys;
                            for (const auto& peer : p2p_service->get().get_connected_peers()) {
                                // Send inv to ALL peers — compact-ready peers already have the block
                                // via cmpctblock and will ignore this, but it guarantees no peer
                                // is silently skipped (e.g. on reconnect where cmpctblock was missed).
                                // CRITICAL: relay-virtual peers use just `address` as their map key
                                // (no :port suffix) — see PeerInfo::to_string(). Without this branch,
                                // every block broadcast silently skips relay-virtual peers because
                                // the wrong key (with trailing :0) doesn't match connected_peers_.
                                peer_keys.push_back(peer.via_relay.has_value()
                                    ? peer.address
                                    : peer.to_string());
                            }
                            const int sent = p2p_service->get().send_to_each(std::move(peer_keys), msg);
                            g_logger.info("[BlockRelay] Broadcast inv to " + std::to_string(sent) +
                                          " peer(s) (universal fallback)");
                            return;
                        }

                        // Broadcast to all peers
                        p2p_service->BroadcastMessage(msg);
                    } else {
                        // Send to specific peer
                        p2p_service->get().send_to_peer(peer_address, msg);
                    }
                });

                // Wire BlockRelayManager validate callback (BlockRelay → Consensus)
                auto chainstate = std::dynamic_pointer_cast<ChainstateService>(ctx_.chainstate);
                auto* block_ingress = ctx_.block_ingress;
                if (chainstate) {
                    block_relay->SetValidateBlockCallback([block_ingress, chainstate, p2p_service, block_download, record_block_header](
                        const Block& block,
                        const std::string& peer_address
                    ) -> dinero::BlockRelayManager::BlockValidationOutcome {
                        using Outcome = dinero::BlockRelayManager::BlockValidationOutcome;
                        // (implicitly constructible from bool; the
                        //  explicit names are used for clarity)
                        try {
                            if (!block_ingress) {
                                g_logger.error("[BlockRelay] Block ingress not available");
                                return Outcome::Rejected;
                            }

                            // Reconstructed/orphan bodies may now have a known parent.
                            record_block_header(peer_address, block.header);
                            const auto accept_result = block_ingress->Submit(block, BlockOrigin::P2P);
                            if (!accept_result.accepted()) {
                                // Losing the single-flight race is not a
                                // rejection: another thread holds this hash and
                                // the outcome is unknown. Reporting it as
                                // Rejected penalised an honest peer.
                                if (accept_result.code ==
                                        BlockRejectCode::CONCURRENT_IN_FLIGHT) {
                                    return Outcome::ConcurrentInFlight;
                                }
                                return Outcome::Rejected;
                            }

                            if (block_download) {
                                if (auto* tip = chainstate->GetActiveTip()) {
                                    block_download->SetLocalTipHeight(static_cast<uint32_t>(tip->height));
                                }
                            }

                            if (p2p_service && chainstate->GetChainDB()) {
                                auto height_result = chainstate->GetChainDB()->getBlockHeight(block.GetHash());
                                if (height_result.status() == Status::Ok) {
                                    p2p_service->get().update_peer_synced_blocks(peer_address, height_result.value());
                                }
                            }

                            return Outcome::Accepted;
                        } catch (const std::exception& e) {
                            g_logger.error("[BlockRelay] Block validation failed: " + std::string(e.what()));
                            return Outcome::Rejected;
                        }
                    });

                    // Full getdata serving retains the selected reader and exact
                    // mixed-body bytes. The legacy callback below remains for
                    // historical compact-block reconstruction only.
                    block_relay->SetFullBlockSource(chainstate);
                    for (const auto& service : services_) {
                        auto ingress = std::dynamic_pointer_cast<BlockIngressService>(service);
                        if (ingress && ingress.get() == ctx_.block_ingress)
                            block_relay->SetOrchardBlockIngress(chainstate, ingress);
                    }


                    // Wire BlockRelayManager retrieve callback (BlockRelay → ChainDB)
                    block_relay->SetRetrieveBlockCallback([chainstate](
                        const uint256& block_hash,
                        Block& out_block
                    ) -> bool {
                        try {
                            std::cout << "[BlockRelay-Retrieve] Looking for block: " << block_hash.GetHex() << std::endl;

                            // Relay runs outside block-ingress ownership. Pin the
                            // selected database only while copying the body;
                            // this guard ends before the external send callback.
                            auto selected = chainstate->AcquireBlockIngressActivationLock();

                            // Retrieve block from ChainDB
                            ChainDB* chain_db = chainstate->GetChainDB();
                            if (!chain_db) {
                                std::cout << "[BlockRelay-Retrieve] ERROR: ChainDB not available!" << std::endl;
                                g_logger.error("[BlockRelay] ChainDB not available");
                                return false;
                            }

                            std::cout << "[BlockRelay-Retrieve] Calling chainstate->getBlockByHash()..." << std::endl;
                            auto result = chainstate->getBlockByHash(block_hash);
                            if (!result.ok()) {
                                std::cout << "[BlockRelay-Retrieve] Block NOT FOUND - status: " << static_cast<int>(result.status()) << std::endl;
                                g_logger.debug("[BlockRelay] Block not found: " +
                                             block_hash.GetHex().substr(0, 16) + "...");
                                return false;
                            }

                            std::cout << "[BlockRelay-Retrieve] Block FOUND!" << std::endl;
                            out_block = result.value();
                            return true;
                        } catch (const std::exception& e) {
                            std::cout << "[BlockRelay-Retrieve] EXCEPTION: " << e.what() << std::endl;
                            g_logger.error("[BlockRelay] Block retrieval failed: " + std::string(e.what()));
                            return false;
                        }
                    });

                    // Phase G.7: Wire BlockRelayManager has_block callback (orphan detection)
                    block_relay->SetHasBlockCallback([chainstate](const uint256& block_hash) -> bool {
                        try {
                            ChainDB* chain_db = chainstate->GetChainDB();
                            if (!chain_db) {
                                return false;
                            }
                            return chainstate->hasBlockByHash(block_hash);
                        } catch (...) {
                            return false;
                        }
                    });
                    std::cout << "[DaemonApp] ✅ Phase G.7 HasBlockCallback wired (orphan detection)" << std::endl;

                    // P2P FIX: Wire ChainDB to BlockRelayManager for parent-check in HandleInv
                    ChainDB* brm_chain_db = chainstate->GetChainDB();
                    if (brm_chain_db) {
                        block_relay->SetChainDB(brm_chain_db);
                        std::cout << "[DaemonApp] ✅ BlockRelayManager.SetChainDB() wired (P2P parent-check)" << std::endl;
                    } else {
                        std::cerr << "[DaemonApp] ⚠️ WARNING: ChainDB is NULL, P2P parent-check DISABLED!" << std::endl;
                    }

                    // Phase P.2: Wire BlockRelayManager block status callback (pruned vs unknown vs corrupted)
                    block_relay->SetGetBlockStatusCallback([chainstate](const uint256& block_hash)
                        -> BlockRelayManager::BlockDataStatus {
                        try {
                            ChainDB* chain_db = chainstate->GetChainDB();
                            if (!chain_db) {
                                return BlockRelayManager::BlockDataStatus::Unknown;
                            }

                            // Check if block index exists
                            CBlockIndex* pindex = chain_db->getBlockIndex(block_hash);
                            if (!pindex) {
                                // Block hash not in our index - never seen it
                                return BlockRelayManager::BlockDataStatus::Unknown;
                            }

                            // Block index exists - check if data is available
                            if (pindex->status & BLOCK_HAVE_DATA) {
                                // Flag says data should exist - if retrieval failed, it's corrupted
                                return BlockRelayManager::BlockDataStatus::Corrupted;
                            } else {
                                // Flag cleared - block was intentionally pruned
                                return BlockRelayManager::BlockDataStatus::Pruned;
                            }
                        } catch (...) {
                            return BlockRelayManager::BlockDataStatus::Unknown;
                        }
                    });
                    std::cout << "[DaemonApp] ✅ Phase P.2 GetBlockStatusCallback wired (pruned vs unknown)" << std::endl;
                }

                std::cout << "[DaemonApp] ✅ Phase G.2 BlockRelayManager callbacks wired" << std::endl;
            }

            // Phase G.3: Wire TxRelayManager callbacks
            if (ctx_.tx_relay) {
                auto tx_relay = ctx_.tx_relay;

                // Wire TxRelayManager send callback (TxRelay → P2P)
                tx_relay->SetSendMessageCallback([p2p_service](
                    const std::string& peer_address,
                    const std::string& command,
                    const std::vector<uint8_t>& payload
                ) {
                    ::P2PMessage msg;
                    msg.command = command;
                    msg.payload = payload;
                    msg.checksum = 0;  // P2PManager will calculate

                    if (peer_address.empty()) {
                        // Broadcast to all peers
                        p2p_service->BroadcastMessage(msg);
                    } else {
                        // Send to specific peer
                        p2p_service->get().send_to_peer(peer_address, msg);
                    }
                });

                // Wire TxRelayManager structured submit callback (TxRelay → MempoolService)
                // Typed ingress preserves P2P origin and structured retryable results
                auto mempool = std::dynamic_pointer_cast<MempoolService>(ctx_.mempool);
                if (mempool) {
                    tx_relay->SetSubmitBodyCallback([mempool](
                        const MempoolTransaction& tx,
                        const std::string& peer_address
                    ) -> TxAcceptResult {
                        try {
                            // Route to MempoolService for mempool validation
                            // relay=false: TxRelayManager handles relay after acceptance
                            return mempool->SubmitBody(tx, TxOrigin::P2P);
                        } catch (const std::exception& e) {
                            g_logger.error("[TxRelay] Transaction validation unavailable for " + peer_address + ": " + std::string(e.what()));
                            return TxAcceptResult::Rejected(TxRejectCode::UNAVAILABLE, e.what());
                        }
                    });

                    // Wire TxRelayManager retrieve callback (TxRelay → MempoolService)
                    tx_relay->SetRetrieveBodyCallback([mempool](
                        const uint256& txid
                    ) -> std::optional<MempoolTransaction> {
                        try {
                            auto use = MempoolService::AcquirePoolUse(mempool);
                            const auto entry = use->Pool().getMempoolEntry(txid);
                            if (!entry) return std::nullopt;
                            return entry->tx;
                        } catch (const std::exception& e) {
                            g_logger.error("[TxRelay] Transaction retrieval failed: " + std::string(e.what()));
                            return std::nullopt;
                        }
                    });
                    tx_relay->SetWaitingTxsCallback([mempool] {
                        return MempoolService::AcquirePoolUse(mempool)->Pool().getTransactionIds();
                    });
                }

                std::cout << "[DaemonApp] ✅ Phase G.3 TxRelayManager callbacks wired" << std::endl;
            }

            // ================================================================
            // Wire Phase N Send Callbacks (Phase N → P2PService)
            // ================================================================

            // HeaderSyncP2P → SendGetheaders
            header_sync->SetSendGetheadersCallback([p2p_service](
                uint64_t peer_id,
                const std::vector<uint256>& locator,
                const uint256& hash_stop
            ) {
                std::string peer_addr = GetPeerAddress(peer_id);
                if (peer_addr.empty()) {
                    for (const auto& peer : p2p_service->get().get_connected_peers()) {
                        if (daemon::HeaderPeerId(peer.to_string()) == peer_id) {
                            peer_addr = peer.to_string();
                            GetPeerID(peer_addr);  // populate the shared reverse map
                            break;
                        }
                    }
                }
                if (peer_addr.empty()) {
                    g_logger.warning("[Phase N] Cannot send getheaders: Unknown peer ID " + std::to_string(peer_id));
                    return false;
                }

                // Convert uint256 locator to hex strings
                std::vector<std::string> locator_hex;
                for (const auto& hash : locator) {
                    locator_hex.push_back(hash.GetHex());
                }

                ::P2PMessage msg = ::P2PMessage::create_getheaders(locator_hex);
                // Before sending: the reply must not meet the receive limit.
                p2p_service->NoteHeadersRequested(peer_addr);
                bool sent = p2p_service->get().send_to_peer(peer_addr, msg);

                if (sent) {
                    g_logger.info("[Phase N] Sent getheaders to " + peer_addr +
                                 " (locator size: " + std::to_string(locator.size()) + ")");
                } else {
                    g_logger.warning("[Phase N] Failed to send getheaders to " + peer_addr);
                }
                return sent;
            });

            // P2P can establish peers before Phase N callbacks are installed.
            // Register that existing set now so the first managed request is
            // not rejected as an unknown peer.
            for (const auto& peer : p2p_service->get().get_connected_peers()) {
                const uint32_t advertised_height =
                    std::max(peer.best_known_height, peer.start_height);
                uint256 peer_best_hash;
                peer_best_hash.SetNull();
                header_sync->OnPeerConnected(
                    GetPeerID(peer.to_string()), advertised_height,
                    peer_best_hash, peer.is_outbound);
                p2p_service->RequestHeaders(
                    peer.to_string(), consensus::HeaderRequestMode::REFRESH,
                    "phase-n-wiring");
            }
            header_sync->StartSync();

            // HeaderSyncP2P → SendHeaders (for responding to getheaders requests)
            header_sync->SetSendHeadersCallback([p2p_service](
                uint64_t peer_id,
                const std::vector<BlockHeader>& headers
            ) {
                std::string peer_addr = GetPeerAddress(peer_id);
                if (peer_addr.empty()) {
                    g_logger.warning("[Phase N] Cannot send headers: Unknown peer ID " + std::to_string(peer_id));
                    return;
                }

                // Serialize headers to hex strings
                std::vector<std::string> header_hexes;
                for (const auto& header : headers) {
                    header_hexes.push_back(header.Serialize());
                }

                ::P2PMessage msg = ::P2PMessage::create_headers(header_hexes);
                bool sent = p2p_service->get().send_to_peer(peer_addr, msg);

                if (sent) {
                    g_logger.info("[Phase N] Sent " + std::to_string(headers.size()) + " headers to " + peer_addr);
                } else {
                    g_logger.warning("[Phase N] Failed to send headers to " + peer_addr);
                }
            });

            // HeaderSyncP2P → DisconnectPeer (on peer switch reasons)
            header_sync->SetDisconnectPeerCallback([p2p_service](
                uint64_t peer_id,
                dinero::consensus::PeerSwitchReason reason
            ) {
                std::string peer_addr = GetPeerAddress(peer_id);
                if (peer_addr.empty()) {
                    g_logger.warning("[Phase N] Cannot disconnect peer: Unknown peer ID " + std::to_string(peer_id));
                    return;
                }

                std::string reason_str = "UNKNOWN";
                switch (reason) {
                    case dinero::consensus::PeerSwitchReason::STALL_TIMEOUT:
                        reason_str = "STALL_TIMEOUT";
                        break;
                    case dinero::consensus::PeerSwitchReason::INVALID_HEADERS:
                        reason_str = "INVALID_HEADERS";
                        break;
                    case dinero::consensus::PeerSwitchReason::PEER_DISCONNECT:
                        reason_str = "PEER_DISCONNECT";
                        break;
                    case dinero::consensus::PeerSwitchReason::SYNC_COMPLETE:
                        reason_str = "SYNC_COMPLETE";
                        break;
                    case dinero::consensus::PeerSwitchReason::NO_PROGRESS:
                        reason_str = "NO_PROGRESS";
                        break;
                }

                g_logger.info("[Phase N] Disconnecting peer " + peer_addr + " (reason: " + reason_str + ")");
                p2p_service->get().disconnect_peer(peer_addr);
            });

            // BlockDownloadScheduler → SendGetdata
            // Phase P.3: CSN requests MSG_UTREEXO_BLOCK (block + proof) instead of MSG_BLOCK
            bool csn_mode = GetConfig().utreexo_stateless;
            auto block_request_last_peer_mutex = std::make_shared<std::mutex>();
            auto block_request_last_peer =
                std::make_shared<std::unordered_map<uint256, std::string>>();
            block_download->SetSendGetDataCallback([p2p_service, csn_mode,
                                                     block_request_last_peer_mutex,
                                                     block_request_last_peer,
                                                     sched = block_download.get()](const uint256& block_hash, uint32_t block_height) {
                // AssumeUTXO history backfill requests raw MSG_BLOCK, not
                // MSG_UTREEXO_BLOCK: archival bridges have the historical bodies
                // but cannot generate the pre-block utreexo inclusion proof for
                // arbitrary historical heights (BridgeNode::GenerateProofForBlock
                // needs a height-1 checkpoint it lacks below its own forest), so a
                // MSG_UTREEXO_BLOCK backfill request goes unserved and wedges the
                // backfill with phantom in-flight. The backfill store path keeps
                // only the raw body and the background validation worker rebuilds
                // the forest itself (assumeutxo_replay), so the proof is
                // unnecessary. Historical tip sync still uses MSG_UTREEXO_BLOCK; active
                // Orchard requests exact typed bytes; receive validates the storage owner.
                const bool for_backfill = sched && sched->CurrentRequestIsBackfill();
                // Use binary format with raw bytes (not hex) to preserve correct byte order
                const auto request_type=SelectBlockRequestInventory(
                    block_hash,csn_mode,for_backfill,block_height);
                if (!request_type) return;
                const uint32_t inv_type=static_cast<uint32_t>(*request_type);
                ::P2PMessage msg = ::P2PMessage::create_getdata_binary(
                    block_hash.begin(), 32, inv_type
                );
                // Send to each connected peer directly (synchronous send_to_peer)
                // instead of broadcast_message (async outbox queue which may be
                // congested during startup and silently drop messages).
                auto peers = p2p_service->get().get_connected_peers();
                if (peers.empty()) {
                    // No peer yet (startup before the first handshake, or between
                    // reconnects): nothing to select. Report the zero-recipient
                    // send so the scheduler releases its slot and retries later,
                    // without the misleading "no NODE_UTREEXO_BRIDGE peers" warning
                    // a phone logged hundreds of times per start.
                    if (sched) sched->NotifyGetDataDispatched(block_hash, 0, std::string());
                    return;
                }
                int sent = 0;
                int eligible = 0;
                std::string selected_peer;

                // A scheduler entry is one logical in-flight request.  Sending
                // it to every peer made each reply arrive two or three times,
                // multiplying block validation/storage work and, under load,
                // causing bilateral blocking-send backpressure.  Rotate one
                // recipient per request instead.  A stale timeout naturally
                // advances the same hash to another peer; if the first socket
                // fails synchronously, try the remaining candidates immediately.
                auto send_one_rotating = [&](const std::vector<std::string>& candidates) {
                    std::unordered_set<std::string> wanted(candidates.begin(),
                                                           candidates.end());
                    std::vector<dinero::daemon::BlockRequestPeerCandidate>
                        peer_candidates;
                    peer_candidates.reserve(wanted.size());
                    for (const auto& peer : peers) {
                        const auto key = peer.to_string();
                        if (wanted.count(key) != 0) {
                            peer_candidates.push_back({key, peer.avg_latency_ms});
                        }
                    }
                    // #299: for backfill, prefer measured low-latency peers;
                    // retries still rotate past the last identity for this hash.
                    auto ordered = dinero::daemon::OrderBlockRequestPeers(
                        peer_candidates, for_backfill);
                    eligible = static_cast<int>(ordered.size());
                    if (ordered.empty()) {
                        return;
                    }

                    // Rotate by peer IDENTITY, not by the numeric position from
                    // get_connected_peers() (its unordered_map order changes on
                    // disconnect/reconnect).  Otherwise a bad peer can move to
                    // the next index in lockstep with a retry and receive the
                    // same frontier hash forever.
                    std::string last_peer;
                    {
                        std::lock_guard<std::mutex> lock(*block_request_last_peer_mutex);
                        auto it = block_request_last_peer->find(block_hash);
                        if (it != block_request_last_peer->end()) {
                            last_peer = it->second;
                        }
                    }

                    size_t start = std::hash<uint256>{}(block_hash) % ordered.size();
                    const std::string preferred_peer = sched
                        ? sched->CurrentRequestPreferredPeer() : std::string();
                    if (!preferred_peer.empty()) {
                        auto preferred_it = std::find(ordered.begin(), ordered.end(), preferred_peer);
                        if (preferred_it != ordered.end()) {
                            start = static_cast<size_t>(std::distance(ordered.begin(), preferred_it));
                        }
                    }
                    if (!last_peer.empty()) {
                        auto last_it = std::find(ordered.begin(), ordered.end(), last_peer);
                        if (last_it != ordered.end()) {
                            start = (static_cast<size_t>(
                                std::distance(ordered.begin(), last_it)) + 1) % ordered.size();
                        }
                    }

                    for (size_t i = 0; i < ordered.size(); ++i) {
                        const std::string& peer_key =
                            ordered[(start + i) % ordered.size()];
                        if (p2p_service->get().send_to_peer(peer_key, msg)) {
                            std::lock_guard<std::mutex> lock(*block_request_last_peer_mutex);
                            // Bound lifetime growth (tip hashes continue forever).
                            // Clearing only resets peer preference; scheduler
                            // request state and correctness are unaffected.
                            constexpr size_t kMaxRememberedBlockRecipients = 131072;
                            if (block_request_last_peer->size() >=
                                    kMaxRememberedBlockRecipients &&
                                block_request_last_peer->count(block_hash) == 0) {
                                block_request_last_peer->clear();
                            }
                            (*block_request_last_peer)[block_hash] = peer_key;
                            selected_peer = peer_key;
                            sent = 1;
                            return;
                        }
                    }
                };

                // Height-aware peer selection: skip peers whose advertised
                // height is below this block — they can't have it and would
                // reply NOTFOUND, and a single NOTFOUND cancels the in-flight
                // request (BlockDownloadScheduler::OnBlockNotFound) and triggers
                // a rescan. So behind/stuck peers in the set poison every
                // catch-up request and stall a far-behind node; excluding them
                // is the fix. Only applied when at least one capable peer
                // remains, so this can never drop to zero recipients (no
                // deadlock): worst case it degrades to the prior broadcast.
                // (PeerInfo is non-copyable — hence a skip-set of keys, not a
                // filtered PeerInfo vector.)
                auto peer_advertised_height = [](const ::PeerInfo& p) -> uint32_t {
                    return std::max({
                        p.best_height,
                        p.best_known_height,
                        p.start_height,
                        p.synced_headers,
                        p.synced_blocks
                    });
                };
                std::unordered_set<std::string> skip_below_height;
                if (block_height > 0) {
                    size_t capable = 0;
                    for (const auto& p : peers) {
                        if (peer_advertised_height(p) >= block_height) ++capable;
                    }
                    if (capable > 0 && capable < peers.size()) {
                        for (const auto& p : peers) {
                            if (peer_advertised_height(p) < block_height) {
                                skip_below_height.insert(p.to_string());
                            }
                        }
                    }
                }

                // An archival bridge can have the requested body despite a
                // stale height announcement. If every height-capable peer has
                // already timed out or returned NOTFOUND, probe such bridges
                // before retrying the same unavailable peers. Keep CSN's
                // bridge-specific filtering and ordinary height filtering as-is.
                if (sched && !csn_mode && !skip_below_height.empty()) {
                    std::vector<dinero::daemon::BlockBodyPeerAvailability>
                        availability;
                    availability.reserve(peers.size());
                    for (const auto& peer : peers) {
                        const auto key = peer.to_string();
                        const bool archival_bridge =
                            p2p_service->get().peer_has_service_flags(
                                key, ServiceFlags::NODE_NETWORK) &&
                            p2p_service->get().peer_has_service_flags(
                                key, ServiceFlags::NODE_UTREEXO_BRIDGE);
                        availability.push_back({key, peer_advertised_height(peer),
                                                archival_bridge});
                    }
                    for (const auto& key :
                            dinero::daemon::LaggingArchivalBridgeFallback(
                                availability, block_height,
                                sched->CurrentRequestSkipPeers())) {
                        skip_below_height.erase(key);
                    }
                }

                // Also skip peers the scheduler has marked body-incapable at or
                // below this height (issue #241). AssumeUTXO/snapshot peers
                // advertise the full chain height but lack pre-snapshot block
                // bodies, so they clear the advertised-height filter above yet
                // still reply NOTFOUND — which cancels the in-flight request and
                // re-broadcasts to the same bad peers, wedging from-genesis IBD.
                // The scheduler records these (keyed by PeerInfo::to_string())
                // from the NOTFOUND path and stages the current skip-set under
                // its own lock immediately before invoking this callback on the
                // same thread, so reading it here is race-free. Same liveness
                // guard as above: never drop to zero recipients.
                if (sched) {
                    const auto& body_incapable = sched->CurrentRequestSkipPeers();
                    if (!body_incapable.empty()) {
                        size_t remaining = 0;
                        for (const auto& p : peers) {
                            const std::string key = p.to_string();
                            if (skip_below_height.count(key) ||
                                body_incapable.count(key)) {
                                continue;
                            }
                            // The liveness guard must count only peers that can
                            // ACTUALLY serve this block. In CSN mode the send set
                            // below is restricted to NODE_UTREEXO_BRIDGE peers, so a
                            // non-bridge peer (e.g. a lone non-bridge seed) must not
                            // satisfy this guard — otherwise body_incapable gets
                            // applied, demoting every bridge peer, the bridge-filtered
                            // send set empties, and block download wedges with phantom
                            // in-flight (scheduler in_flight pinned, 0 actually sent).
                            if (csn_mode &&
                                !p2p_service->get().peer_has_service_flags(
                                    key, ServiceFlags::NODE_UTREEXO_BRIDGE)) {
                                continue;
                            }
                            ++remaining;
                        }
                        if (remaining > 0) {
                            for (const auto& key : body_incapable) {
                                skip_below_height.insert(key);
                            }
                        }
                    }
                }

                if (csn_mode) {
                    std::vector<std::string> archival_bridge_peers;
                    std::vector<std::string> limited_bridge_peers;
                    archival_bridge_peers.reserve(peers.size());
                    limited_bridge_peers.reserve(peers.size());
                    for (const auto& peer : peers) {
                        std::string peer_key = peer.to_string();
                        if (skip_below_height.count(peer_key)) {
                            continue;  // peer's height is below this block
                        }
                        if (!p2p_service->get().peer_has_service_flags(peer_key, ServiceFlags::NODE_UTREEXO_BRIDGE)) {
                            continue;
                        }
                        if (p2p_service->get().peer_has_service_flags(peer_key, ServiceFlags::NODE_NETWORK)) {
                            archival_bridge_peers.push_back(std::move(peer_key));
                        } else {
                            limited_bridge_peers.push_back(std::move(peer_key));
                        }
                    }

                    const std::vector<std::string>* selected_bridge_peers = nullptr;
                    if (!archival_bridge_peers.empty()) {
                        selected_bridge_peers = &archival_bridge_peers;
                    } else if (!limited_bridge_peers.empty()) {
                        selected_bridge_peers = &limited_bridge_peers;
                        g_logger.warning("[CSN] No archival NODE_UTREEXO_BRIDGE peers available for block " +
                                         block_hash.GetHex().substr(0, 16) +
                                         "...; falling back to limited bridge peers");
                    }

                    if (selected_bridge_peers && !selected_bridge_peers->empty()) {
                        send_one_rotating(*selected_bridge_peers);
                    } else {
                        // Backward-compatible fallback for mixed networks without bridge advertisements.
                        g_logger.warning("[CSN] No NODE_UTREEXO_BRIDGE peers available for block " +
                                         block_hash.GetHex().substr(0, 16) +
                                         "...; falling back to all peers");
                        std::vector<std::string> fallback_peers;
                        fallback_peers.reserve(peers.size());
                        for (const auto& peer : peers) {
                            std::string peer_key = peer.to_string();
                            if (skip_below_height.count(peer_key)) {
                                continue;  // peer's height is below this block
                            }
                            fallback_peers.push_back(std::move(peer_key));
                        }
                        send_one_rotating(fallback_peers);
                    }
                } else {
                    std::vector<std::string> eligible_peers;
                    eligible_peers.reserve(peers.size());
                    for (const auto& peer : peers) {
                        std::string peer_key = peer.to_string();
                        if (skip_below_height.count(peer_key)) {
                            continue;  // peer's height is below this block
                        }
                        eligible_peers.push_back(std::move(peer_key));
                    }
                    send_one_rotating(eligible_peers);
                }
                g_logger.info("[Phase N] Sent getdata(" +
                             std::string(BlockRequestInventoryName(*request_type)) +
                             ") for block " + block_hash.GetHex() +
                             " to " + std::to_string(sent) + "/" +
                             std::to_string(eligible) + " eligible peers");

                // Phantom in-flight guard: tell the scheduler how many peers this
                // getdata actually reached. If 0 (every capable peer filtered out
                // by the CSN bridge filter + body-incapable skip-set), the
                // scheduler must release the in-flight slot it pre-reserved in
                // RequestNextBlock() — otherwise max_in_flight such zero-recipient
                // sends pin the whole download window and freeze the tip.
                if (sched) {
                    sched->NotifyGetDataDispatched(block_hash, static_cast<size_t>(sent),
                                                   selected_peer);
                }
            });

            // BlockDownloadScheduler → ConnectBlock (drains stored blocks to chainstate in order)
            {
                auto chainstate_for_drain = ctx_.chainstate;
                auto prune_for_drain = ctx_.prune;
                block_download->SetConnectBlockCallback(
                    [chainstate_for_drain, prune_for_drain](const Block& block, const std::string& source) -> dinero::consensus::ConnectBlockResult {
                        if (!chainstate_for_drain) {
                            return dinero::consensus::ConnectBlockResult::TEMPORARY_FAIL;
                        }
                        auto result = chainstate_for_drain->ProcessIncomingStoredBlock(block, source);
                        if (result == dinero::consensus::ConnectBlockResult::CONNECTED && prune_for_drain) {
                            prune_for_drain->triggerPruneIfNeeded();
                        }
                        return result;
                    }
                );

                // Exact typed bytes use the same bounded canonical ingress queue.
                // The scheduler releases its mutex before invoking this callback.
                std::weak_ptr<BlockIngressService> typed_ingress_owner;
                for (const auto& service : services_) {
                    auto ingress = std::dynamic_pointer_cast<BlockIngressService>(service);
                    if (ingress && ingress.get() == ctx_.block_ingress) typed_ingress_owner = ingress;
                }
                block_download->SetConnectBlockBytesCallback(
                    [typed_ingress_owner, chainstate_for_drain, parallel=ctx_.parallel_block_download, prune_for_drain](const std::vector<uint8_t>& bytes,
                        const uint256& hash, uint32_t height, const std::string&) {
                        using Result = dinero::consensus::ConnectBlockResult;
                        auto ingress=typed_ingress_owner.lock();
                        const auto received=SubmitDownloadedOrchardBlock(chainstate_for_drain,ingress,parallel,bytes,hash,height);
                        const auto drained=DrainResultForOrchardDisposition(received);
                        if (drained!=Result::CONNECTED) return drained;
                        if (prune_for_drain) {
                            try { prune_for_drain->triggerPruneIfNeeded(); } catch (...) {}
                        }
                        return Result::CONNECTED;
                    });

                // Compact Orchard has a typed canonical path distinct from
                // historical CSN proof validation. Keep stateless mode enabled.
                if (GetConfig().utreexo_stateless) {
                    block_download->SetCompactOrchardConnectCallback(
                        [typed_ingress_owner, chainstate_for_drain, parallel=ctx_.parallel_block_download,
                         prune_for_drain](const std::vector<uint8_t>& bytes,
                            const uint256& hash, uint32_t height, const std::string&) {
                            using Result = dinero::consensus::ConnectBlockResult;
                            const auto received=SubmitDownloadedCompactOrchardBlock(
                                chainstate_for_drain,typed_ingress_owner.lock(),parallel,bytes,hash,height);
                            const auto drained=DrainResultForOrchardDisposition(received);
                            if (drained!=Result::CONNECTED) return drained;
                            if (prune_for_drain) {
                                try { prune_for_drain->triggerPruneIfNeeded(); } catch (...) {}
                            }
                            return Result::CONNECTED;
                        });
                }

                // BlockDownloadScheduler → GetTipHeight (queries actual chainstate tip for drain ordering)
                block_download->SetGetTipHeightCallback(
                    [chainstate_for_drain]() -> uint32_t {
                        if (!chainstate_for_drain) return 0;
                        // The scheduler can refresh on every tick. Read the
                        // published value snapshot, never the bare tip pointer.
                        const auto published = chainstate_for_drain->GetPublishedTipHeight();
                        return published ? *published : 0;
                    }
                );

                // In CSN/stateless mode, ordered proof validation drives
                // activation. The scheduler should download/store blocks, but
                // must not connect flat-file bodies directly.
                block_download->SetStatelessMode(GetConfig().utreexo_stateless);

                // BlockDownloadScheduler → GetBlockHashAtHeight (fork detection in ScanForMissingBlocks)
                block_download->SetGetBlockHashAtHeightCallback(
                    [chainstate_for_drain](uint32_t height, uint256& out_hash) -> bool {
                        if (!chainstate_for_drain) return false;
                        return chainstate_for_drain->GetPublishedActiveHashAtHeight(
                            height, out_hash);
                    }
                );
            }

            // BlockDownloadScheduler → DisconnectPeer (on invalid block)
            block_download->SetDisconnectPeerCallback([p2p_service](
                uint64_t peer_id,
                const std::string& reason
            ) {
                std::string peer_addr = GetPeerAddress(peer_id);
                if (peer_addr.empty()) {
                    g_logger.warning("[Phase N] Cannot disconnect peer: Unknown peer ID " + std::to_string(peer_id));
                    return;
                }

                g_logger.info("[Phase N] Disconnecting peer " + peer_addr + " (reason: " + reason + ")");
                p2p_service->get().disconnect_peer(peer_addr);
            });

            std::cout << "[DaemonApp] ✅ Phase N components wired to P2PService (bidirectional)" << std::endl;
            std::cout << "[DaemonApp]    - Receive: OnHeaders → HeaderSyncP2P, OnNewBlock → BlockDownloadScheduler" << std::endl;
            std::cout << "[DaemonApp]    - Send: HeaderSyncP2P/BlockDownloadScheduler → P2PService" << std::endl;

            if (ctx_.block_download && ctx_.header_chain && ctx_.chainstate) {
                // FIX 2 (issue #186): drive the deferred snapshot bootstrap from
                // this periodic, daemon-thread path (headers are continuously
                // synced here). Once headers reach the snapshot base hash it
                // loads; if they pass the base height without it, it gives up to
                // full IBD. Runs on the daemon thread (not under the scheduler
                // mutex), so the heavy LoadSnapshot is safe here. No-op unless a
                // bootstrap is pending. Block download stays deferred (scheduler
                // SetDeferCheck) until this resolves.
                ctx_.chainstate->TryDeferredSnapshotBootstrap();

                // #441: copy under the selector's lock.
                consensus::HeaderIndexEntry best_copy{};
                const bool have_best = ctx_.header_chain->GetBestHeaderCopy(best_copy);
                auto* active = ctx_.chainstate->GetActiveTip();
                const auto peers = p2p_service->get().get_connected_peers();
                if (have_best && active && best_copy.height > active->height && !peers.empty()) {
                    std::cout << "[DaemonApp] Bootstrapping block download from persisted header backlog "
                              << "(header=" << best_copy.height
                              << ", active=" << active->height
                              << ", peers=" << peers.size() << ")" << std::endl;
                    block_download->OnHeadersProcessed();
                    block_download->Tick();
                }
            }

            // The scheduler's retry/drain machinery must not depend on another
            // network event arriving. It idles at a low cadence when converged
            // and services tip gaps every 150ms while work is pending.
            block_download->StartConvergenceDriver();

            // ═══════════════════════════════════════════════════════════════════════════
            // Phase G: Wire Parallel Block Download Scheduler (10-20× IBD speedup)
            // ═══════════════════════════════════════════════════════════════════════════
            if (ctx_.parallel_block_download) {
                std::cout << "[DaemonApp] Wiring ParallelBlockDownloadScheduler..." << std::endl;

                auto parallel_download = ctx_.parallel_block_download;
                if (ctx_.peer_scoring) {
                    auto peer_scoring = ctx_.peer_scoring;
                    parallel_download->setPeerScoreProvider(
                        [peer_scoring](const peer_id_t& peer_id) -> double {
                            if (!peer_scoring) {
                                return -1.0;
                            }
                            const int32_t misbehavior_score = peer_scoring->getScore(peer_id);
                            return std::max(0.0, 100.0 - static_cast<double>(misbehavior_score));
                        }
                    );
                }
                std::vector<peer_id_t> connected_peer_ids;
                for (const auto& peer : p2p_service->get().get_connected_peers()) {
                    connected_peer_ids.push_back(peer.to_string());
                }
                if (!connected_peer_ids.empty()) {
                    parallel_download->registerPeers(connected_peer_ids);
                }

                // Wire block received notification
                // When a block is received, notify the parallel scheduler
                auto existing_on_block = p2p_service->OnNewBlock;
                p2p_service->OnNewBlock = [existing_on_block, parallel_download](
                    const std::string& peer_addr,
                    const ::P2PMessage& msg
                ) {
                    // Call existing handler first
                    if (existing_on_block) {
                        existing_on_block(peer_addr, msg);
                    }

                    // Typed completion belongs to exact canonical queue acceptance.
                    // Never decode typed/refused bytes as a historical Block or
                    // clear a parallel flight merely because storage succeeded.
                    if (ClassifyNetworkBlock(msg.payload).family!=NetworkBlockFamily::Historical) return;
                    // Notify parallel scheduler
                    if (parallel_download) {
                        try {
                            Block block = DeserializeBlockFromP2PMessage(msg);
                            parallel_download->notifyBlockReceived(block.GetHash());
                        } catch (...) {
                            // Block deserialization already logged by existing handler
                        }
                    }
                };

                // Process the scheduler queue periodically (via OnTick if available, or rely on block_download->Tick())
                std::cout << "[DaemonApp] ✅ ParallelBlockDownloadScheduler wired (Phase G)" << std::endl;
            }
        }
    }

    // ═══════════════════════════════════════════════════════════════════
    // CONSENSUS PARAMETERS LOG (runtime breadcrumb)
    // ═══════════════════════════════════════════════════════════════════
    {
        Consensus consensus;
        char pow_limit_hex[11], anchor_hex[11];
        std::snprintf(pow_limit_hex, sizeof(pow_limit_hex), "0x%08x", consensus.powLimitBits);
        std::snprintf(anchor_hex, sizeof(anchor_hex), "0x%08x", consensus.asertAnchorBits);
        std::cout << "\n[DaemonApp] ═══════════════════════════════════════════════════════" << std::endl;
        std::cout << "[DaemonApp] CONSENSUS DIFFICULTY PARAMETERS (ASERT from block 1)" << std::endl;
        std::cout << "[DaemonApp]   powLimitBits (floor):    " << pow_limit_hex << " (50× easier than Bitcoin)" << std::endl;
        std::cout << "[DaemonApp]   asertAnchorBits:         " << anchor_hex << std::endl;
        std::cout << "[DaemonApp]   asertAnchorHeight:       " << consensus.asertAnchorHeight << std::endl;
        std::cout << "[DaemonApp]   asertHalfLifeSec:        " << consensus.asertHalfLifeSec << " sec" << std::endl;
        std::cout << "[DaemonApp] ═══════════════════════════════════════════════════════\n" << std::endl;
    }

    if (chain_db_) {
        const auto tip = chain_db_->getTip();
        const auto notice = daemon::OrchardLightNodeNotice(
            Params(), GetConfig().utreexo_stateless, tip.ok() && tip->height > 0 ? uint32_t(tip->height) : 0);
        if (!notice.empty()) std::cerr << "[DaemonApp] ⚠️  " << notice << std::endl;
    }

    std::cout << "[DaemonApp] All services initialized successfully" << std::endl;
    init_succeeded = true;
    return true;
}

bool DaemonApp::PersistFreshStoreGenesisRecords() {
    if (!FreshStoreCreated() || !started_) return false;
    auto chainstate = std::dynamic_pointer_cast<ChainstateService>(ctx_.chainstate);
    const bool ok = chainstate && chainstate->PersistGenesisStorageRecords();
    std::cout << "[DaemonApp] Fresh store genesis records "
              << (ok ? "persisted; restarting to upgrade storage" : "NOT persisted; storage stays legacy") << std::endl;
    return ok;
}

bool DaemonApp::Start() {
    if (started_) {
        std::cerr << "[DaemonApp] Already started" << std::endl;
        return false;
    }

    // ═══════════════════════════════════════════════════════════════════
    // Phase F.2: Load mining restart state at daemon startup
    // ═══════════════════════════════════════════════════════════════════
    //
    // Contract: E.3 - Restart Semantics
    // - Set is_fresh_start = true (this is a daemon restart)
    // - Load mining_was_active_before from persistence
    // - Do NOT auto-start mining (services will respect this flag)
    //
    // CRITICAL: Must happen BEFORE services start (mining needs this state)
    // ═══════════════════════════════════════════════════════════════════

    std::cout << "[DaemonApp] Loading mining restart state..." << std::endl;

    // Set is_fresh_start = true (this is a daemon restart)
    ctx_.is_fresh_start = true;

    // Load mining_was_active_before from persistence
    std::string mining_state_path = "mining_state.dat";
    if (ctx_.config) {
        auto config = std::dynamic_pointer_cast<ConfigService>(ctx_.config);
        if (config) {
            mining_state_path = config->DataDir() + "/mining_state.dat";
        }
    }

    // Best effort load - never blocks startup
    try {
        std::ifstream file(mining_state_path, std::ios::binary);
        if (file.is_open()) {
            // Simple binary format: 1 byte boolean
            uint8_t state = 0;
            file.read(reinterpret_cast<char*>(&state), sizeof(state));
            file.close();

            ctx_.mining_was_active_before = (state != 0);

            std::cout << "[DaemonApp] ✅ Mining restart state loaded: mining_was_active_before="
                      << (ctx_.mining_was_active_before ? "true" : "false") << std::endl;
        } else {
            // No persisted state (first run or clean state)
            ctx_.mining_was_active_before = false;
            std::cout << "[DaemonApp] ℹ️  No mining state file found (first run or clean state)" << std::endl;
        }
    } catch (const std::exception& e) {
        ctx_.mining_was_active_before = false;
        std::cout << "[DaemonApp] ⚠️  Mining state load error: " << e.what() << " (non-fatal, defaulting to false)" << std::endl;
    }

    std::cout << "[DaemonApp] ✅ Restart state initialized: is_fresh_start=true, mining_was_active_before="
              << (ctx_.mining_was_active_before ? "true" : "false") << std::endl;

    // ═══════════════════════════════════════════════════════════════════
    // Phase R.9: Wire Ring Signature DBs to BlockValidator and Mempool
    // ═══════════════════════════════════════════════════════════════════
    // Must be done AFTER services Init() (BlockValidator created during
    // ChainstateService::Init()) but BEFORE services Start() so that
    // ChainstateService::Start() → ActivateBestChain() → ConnectBlock()
    if (ctx_.mempool && ctx_.mempool->isInitialized() && ctx_.chainstate) {
        auto pool_use = MempoolService::AcquirePoolUse(ctx_.mempool);
        auto& mempool = pool_use->Pool();
        auto chainstate = std::dynamic_pointer_cast<ChainstateService>(ctx_.chainstate);
        if (chainstate) {
            mempool.setShieldedState(chainstate->GetShieldedCommitmentTree(),
                                     chainstate->GetShieldedNullifierSet());
            std::cout << "[DaemonApp] ✅ Shielded state wired to Mempool" << std::endl;
        }
    }

    // A scheduled profile may replay selected blocks in ChainstateService::Start.
    // Install its real, running mailbox consumers before that pass or P2P starts.
    // Early worker reads defer until their initialized services grant ownership;
    // retained outbox work and the normal periodic pass remain authoritative.
    const auto start_runtime_delivery=[this]() -> bool {
        try {
            runtime_delivery_worker_=std::make_unique<RuntimeDeliveryWorker>(ctx_.chainstate,ctx_.wallet);
            runtime_delivery_worker_->Start();
            if(pool_manager_runtime_) {
                pool_manager_runtime_->startMaintenanceThread();
                std::cout << "[DaemonApp] Pool maintenance worker started; accounting remains asynchronous" << std::endl;
            }
    #ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
            if (Params().orchard_activation_height!=UINT32_MAX) {
                if (!consensus::OrchardProfileConfigurationValid(Params()))
                    throw std::runtime_error("Invalid configured Orchard notification profile");
                const auto config=std::dynamic_pointer_cast<ConfigService>(ctx_.config);
                if (!config || !ctx_.chainstate)
                    throw std::runtime_error("Runtime notification configuration unavailable");
                if (config->GetBool("lightning.oracles.enable",false))
                    throw std::runtime_error("Configured legacy oracles have no typed notification adapter");
            const bool expects_pool=config->GetBool("pool.accounting.enable",false) && GetConfig().allow_pool_mining;
                if (expects_pool!=static_cast<bool>(pool_manager_runtime_))
                    throw std::runtime_error("Configured pool accounting owner unavailable");
                // The daemon owns these actual workers. Vault attachment may occur
                // later; its worker phase remains installed even before attachment.
                // Legacy family absence is checked from ChainstateService's real
                // registrations by installation, not inferred from a socket error.
                const std::array<RuntimeConsumerBinding,static_cast<size_t>(RuntimeConsumerKind::Count)> bindings{{
                    {RuntimeConsumerKind::WalletAndReadmission,MakeRuntimeWalletNotifications(*runtime_delivery_worker_)},
                    {RuntimeConsumerKind::PoolAccounting,pool_manager_runtime_?MakeRuntimePoolNotifications(*pool_manager_runtime_):nullptr},
                    {RuntimeConsumerKind::ChainOracle,nullptr},
                    {RuntimeConsumerKind::TimeOracle,nullptr},
                    {RuntimeConsumerKind::TransactionOracle,nullptr},
                    {RuntimeConsumerKind::Vault,MakeRuntimeVaultNotifications(*runtime_delivery_worker_)},
                    {RuntimeConsumerKind::ExtraWalletNotifiers,nullptr}
                }};
                auto notifications=std::make_shared<RuntimeNotificationComposition>(bindings);
                ctx_.chainstate->setRuntimeBlockNotifications(notifications);
                runtime_notifications_=std::move(notifications);
                std::cout << "[DaemonApp] Typed runtime notifications installed; consumer recovery remains asynchronous" << std::endl;
            }
    #endif
            std::cout << "[DaemonApp] Runtime delivery worker started; recovery remains asynchronous" << std::endl;
        } catch (const std::exception& e) {
            std::cerr << "[DaemonApp] Runtime delivery worker startup failed: " << e.what() << std::endl;
            Stop();
            return false;
        } catch (...) {
            std::cerr << "[DaemonApp] Runtime delivery worker startup failed" << std::endl;
            Stop();
            return false;
        }
        return true;
    };
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
    if (Params().orchard_activation_height!=UINT32_MAX) {
        // Enable the existing complete Stop path if any subsequent Start fails.
        started_=true;
        if (!start_runtime_delivery()) return false;
    }
#endif

    std::cout << "[DaemonApp] Starting core services..." << std::endl;

    for (auto& service : services_) {
        if (service == ctx_.rpc) {
            std::cout << "[DaemonApp] Deferring " << service->Name()
                      << " listener start until startup recovery completes" << std::endl;
            continue;
        }
        if (service == ctx_.p2p) {
            auto chainstate = std::dynamic_pointer_cast<ChainstateService>(ctx_.chainstate);
            std::string reason;
            if (chainstate && !chainstate->LeaveOldShieldedRulesBranch(reason)) {
                std::cerr << "[DaemonApp] This node followed blocks that are no longer valid and could not undo them: "
                          << reason << ". Start once with --reindex, or import a new snapshot if this node was "
                             "started from one. Your wallet is not affected." << std::endl;
                Stop();
                return false;
            }
        }
        if (StopRequestedWhileStarting()) {
            Stop();
            return false;
        }
        if (service == ctx_.wallet) startup::Progress("wallets");
        if (service == ctx_.p2p) startup::Progress("network");
        std::cout << "[DaemonApp] Starting " << service->Name() << "..." << std::endl;
        if (!service->Start()) {
            if (!StopRequestedWhileStarting()) std::cerr << "[DaemonApp] ❌ Failed to start " << service->Name() << std::endl;
            // Stop services that were already started
            Stop();
            return false;
        }
        std::cout << "[DaemonApp] ✅ " << service->Name() << " started" << std::endl;
        // A recovery copy still has a temporary v2 index at genesis. Starting
        // the legacy wallet worker here rewinds the copied wallet to height
        // zero and invalidates its delivery receipt. Only start the wallet
        // and listeners on the real pass, once the v3 index is ready.
        if (fresh_store_bootstrap_only_ && service == ctx_.chainstate &&
            locked_datadir_guard_ &&
            daemon::RecoveryTargetState(locked_datadir_guard_->DataDir()) == "complete") {
            started_ = true;
            std::cout << "[DaemonApp] Recovery bootstrap stopped before wallet startup" << std::endl;
            return true;
        }
    }

    std::cout << "[DaemonApp] ✅ Core services started" << std::endl;

    // Full-state marker discipline is not compact recovery authority. Compact
    // startup has already authenticated its retained proof and current state;
    // preserve advisory markers without calling legacy undo/restamp helpers.
    if (!GetConfig().utreexo_stateless || !chain_db_ ||
        !storage::ReadOrchardCompactStorageBinding(*chain_db_)) {
        const std::filesystem::path post_start_data_dir =
            ctx_.config ? std::filesystem::path(std::dynamic_pointer_cast<ConfigService>(ctx_.config)->DataDir())
                        : std::filesystem::path{};
        std::string marker_error;
        const auto recovery_marker =
            daemon::ReadChainstateRecoveryMarker(post_start_data_dir, &marker_error);
        if (recovery_marker.has_value()) {
            auto chainstate = std::dynamic_pointer_cast<ChainstateService>(ctx_.chainstate);
            if (chainstate) {
                std::string alignment_reason;
                const auto undo_report =
                    chainstate->AuditUndoMetadataForRestamp(/*max_blocks_back=*/1024,
                                                            /*apply=*/false,
                                                            /*include_ok=*/false);
                if (undo_report.restampable > 0 || undo_report.failed > 0) {
                    std::cout << "[DaemonApp] ℹ️  Retaining chainstate recovery marker: undo metadata "
                                 "audit still reports restampable="
                              << undo_report.restampable
                              << " failed=" << undo_report.failed << "\n";
                } else if (chainstate->IsCanonicalStateAligned(&alignment_reason)) {
                    std::string clear_error;
                    if (!daemon::ClearChainstateRecoveryMarker(post_start_data_dir, &clear_error)) {
                        std::cerr << "[DaemonApp] ⚠️  Canonical state is healthy, but failed to clear stale "
                                     "chainstate recovery marker: "
                                  << clear_error << std::endl;
                    } else {
                        std::cout << "[DaemonApp] ✅ Cleared stale chainstate recovery marker after healthy startup\n";
                    }
                } else {
                    std::cout << "[DaemonApp] ℹ️  Retaining chainstate recovery marker: canonical state not yet "
                                 "aligned ("
                              << alignment_reason << ")\n";
                }
            }
        } else if (!marker_error.empty()) {
            std::cerr << "[DaemonApp] ⚠️  Failed to read chainstate recovery marker post-start: "
                      << marker_error << std::endl;
        }
    }

    // ═══════════════════════════════════════════════════════════════════
    // Wire BlockAssembler to Mempool (deferred from InitializeServices)
    // MUST happen after services Init() because Mempool is created in Init()
    // ═══════════════════════════════════════════════════════════════════
    if (ctx_.block_assembler) {
        ctx_.block_assembler->SetHeaderChainSelector(ctx_.header_chain);
    }
    if (ctx_.block_assembler && ctx_.mempool && ctx_.mempool->isInitialized()) {
        std::weak_ptr<ChainstateService> weak_chain = ctx_.chainstate;
        ctx_.block_assembler->SetChainstateReadGuardFactory([weak_chain]()
            -> std::unique_ptr<BlockAssembler::ChainstateReadGuard> {
            return ChainstateService::AcquireMiningReadGuard(weak_chain.lock());
        });
        std::weak_ptr<MempoolService> weak_pool = ctx_.mempool;
        ctx_.block_assembler->SetMempoolAccessFactory([weak_pool]() -> std::unique_ptr<MempoolAccess> {
            return MempoolService::AcquirePoolUse(weak_pool.lock());
        });
        std::cout << "[DaemonApp] ✅ BlockAssembler wired to Mempool" << std::endl;
    } else if (ctx_.block_assembler) {
        std::cerr << "[DaemonApp] ⚠️  BlockAssembler created but Mempool not available" << std::endl;
    }

    // Phase 2: Initialize ParallelBlockValidator with IConsensusUTXOSet directly (no adapter chain)
    if (ctx_.chainstate && ctx_.chainstate_guard) {
        auto chainstate = std::dynamic_pointer_cast<ChainstateService>(ctx_.chainstate);
        if (chainstate) {
            auto* utxo_set = chainstate->GetConsensusUTXOSet();
            if (utxo_set) {
                auto validator_config = dinero::consensus::ParallelBlockValidator::Config::forNormalOperation();
                validator_config.parallel_threshold = 10;

                std::shared_ptr<dinero::consensus::ParallelBlockValidator> parallel_validator(
                    new dinero::consensus::ParallelBlockValidator(
                        utxo_set,
                        ctx_.chainstate_guard.get(),
                        validator_config
                    )
                );

                ctx_.parallel_validator = parallel_validator;

                auto* forest = &utxo_set->GetForest();
                std::cout << "[DaemonApp] ParallelBlockValidator initialized (threshold: "
                          << validator_config.parallel_threshold << " tx)" << std::endl;
                std::cout << "[DaemonApp]    Forest leaves: " << forest->getNumLeaves() << std::endl;
                std::cout << "[DaemonApp]    Workers: " << (validator_config.worker_threads == 0 ? "auto" : std::to_string(validator_config.worker_threads))
                          << ", Parallel: " << (validator_config.enable_parallel ? "enabled" : "disabled") << std::endl;
            } else {
                std::cout << "[DaemonApp] ParallelBlockValidator skipped (ConsensusUTXOSet not available)" << std::endl;
            }
        }
    } else {
        std::cout << "[DaemonApp] ParallelBlockValidator skipped (chainstate not initialized)" << std::endl;
    }

    // Phase 6B: Instantiate ValidationQueue as the authoritative scheduler for
    // network block ingress. The queue owns ordering/backpressure/prevalidation,
    // but final acceptance still hands off to the canonical BlockAcceptor path.
    if (ctx_.chainstate && ctx_.chainstate_guard) {
        auto chainstate = std::dynamic_pointer_cast<ChainstateService>(ctx_.chainstate);
        if (chainstate) {
            auto* utxo_set = chainstate->GetConsensusUTXOSet();
            if (utxo_set) {
                auto queue_config = chainstate->IsInIBD()
                    ? dinero::consensus::ValidationQueue::Config::forIBD()
                    : dinero::consensus::ValidationQueue::Config::forNormalOperation();

                ctx_.validation_queue = std::make_shared<dinero::consensus::ValidationQueue>(
                    utxo_set,
                    ctx_.chainstate_guard.get(),
                    queue_config
                );

                BlockIngressService::PrepareQueue(*ctx_.validation_queue);

                ctx_.validation_queue->setBlockApplyCallback([](const Block& block) -> BlockAcceptResult {
                    return BlockAcceptor::AcceptBlockFromPeer(block, "validation-queue");
                });

                ctx_.validation_queue->start();
                std::cout << "[DaemonApp] ValidationQueue started (mode: "
                          << (chainstate->IsInIBD() ? "IBD" : "normal")
                          << ", max_in_flight=" << queue_config.max_in_flight_blocks
                          << ", max_queued=" << queue_config.max_queued_blocks << ")" << std::endl;
            } else if (GetConfig().utreexo_stateless &&
                       Params().orchard_activation_height != UINT32_MAX &&
                       consensus::OrchardProfileConfigurationValid(Params())) {
                // Root-only Orchard owners deliberately have no full forest.
                // They still need the canonical typed-task scheduler: each task
                // owns its proofs and selected-state validation/application.
                // This immutable queue mode refuses historical Block jobs and
                // constructs no full UTXO owner, validator or script worker pool.
                const auto queue_config = chainstate->IsInIBD()
                    ? dinero::consensus::ValidationQueue::Config::forIBD()
                    : dinero::consensus::ValidationQueue::Config::forNormalOperation();
                ctx_.validation_queue = dinero::consensus::ValidationQueue::CreateCanonicalOnly(queue_config);
                ctx_.validation_queue->start();
                std::cout << "[DaemonApp] ValidationQueue started (canonical-only compact Orchard)" << std::endl;
            } else {
                std::cout << "[DaemonApp] ValidationQueue skipped (ConsensusUTXOSet not available)" << std::endl;
            }
        }
    } else {
        std::cout << "[DaemonApp] ValidationQueue skipped (chainstate not initialized)" << std::endl;
    }

    // Phase 10e: Wire Utreexo forest and UTXO provider to BlockAssembler for block template commitments
    // This enables stratum-mined blocks to have valid Utreexo roots
    // Must be done AFTER chainstate->Init() because Utreexo forest is created during Init()
    if (ctx_.chainstate && ctx_.block_assembler) {
        auto chainstate = std::dynamic_pointer_cast<ChainstateService>(ctx_.chainstate);
        if (chainstate) {
            auto utreexo_forest = chainstate->utreexoForest();
            auto utxo_index = chainstate->utxoIndex();

            auto* consensus_utxo_set = chainstate->GetConsensusUTXOSet();
            if (utreexo_forest && consensus_utxo_set &&
                (!GetConfig().utreexo_stateless || utxo_index)) {
                ctx_.block_assembler->SetConsensusUTXOSet(consensus_utxo_set);
                if (!GetConfig().utreexo_stateless) {
                    // Covered operations retain the selected-chain guard. Mining
                    // full-node inputs must not depend on local wallet ownership.
                    std::shared_ptr<consensus::IUTXOProvider> provider(
                        static_cast<consensus::IUTXOProvider*>(consensus_utxo_set),
                        [](consensus::IUTXOProvider*) {});
                    ctx_.block_assembler->SetUTXOProvider(std::move(provider));
                } else {
                    // Keep existing stateless behavior pending pre-base/oracle qualification.
                    ctx_.block_assembler->SetUTXOProvider(
                        std::make_shared<consensus::WalletUTXOAdapter>(utxo_index));
                }

                // Wire BlockValidator for Utreexo root computation (single source of truth)
                // This ensures BlockAssembler uses the same ComputeUtreexoRootPure as validation
                auto block_validator = chainstate->GetBlockValidator();
                if (block_validator) {
                    ctx_.block_assembler->SetBlockValidator(block_validator);
                    std::cout << "[DaemonApp] ✅ BlockValidator wired to BlockAssembler (Utreexo oracle)" << std::endl;
                }

                std::cout << "[DaemonApp] ✅ Utreexo forest and UTXO provider wired to BlockAssembler (Phase 10e)" << std::endl;
                // Note: BridgeNode for Phase P.2 is created earlier where OnGetData lambda is set up
            } else {
                if (!utreexo_forest) {
                    std::cout << "[DaemonApp] ⚠️  Utreexo forest not available - mining templates will have zero roots" << std::endl;
                }
                if (!utxo_index) {
                    std::cout << "[DaemonApp] ⚠️  UTXO index not available - mining templates will have zero roots" << std::endl;
                }
            }
        }
    } else {
        std::cout << "[DaemonApp] ⚠️  Phase 10e skipped (BlockAssembler or chainstate not initialized)" << std::endl;
    }

    // Step B: Create per-service JSON loggers for separate log files.
    // Bring these up before mempool reload so startup recovery is captured in
    // the per-service logs too.
    std::cout << "[DaemonApp] Initializing per-service JSON loggers..." << std::endl;

    // Get data directory for log file paths
    std::string datadir = ctx_.config ?
        std::dynamic_pointer_cast<ConfigService>(ctx_.config)->DataDir() :
        "~/.dinero";

    wallet_logger_ = std::make_unique<JsonLogger>(datadir + "/wallet.log", "wallet");
    p2p_logger_ = std::make_unique<JsonLogger>(datadir + "/p2p.log", "p2p");
    mining_logger_ = std::make_unique<JsonLogger>(datadir + "/mining.log", "mining");
    mempool_logger_ = std::make_unique<JsonLogger>(datadir + "/mempool.log", "mempool");

    // Wire up the per-service loggers to the context
    ctx_.wallet_logger = wallet_logger_.get();
    ctx_.p2p_logger = p2p_logger_.get();
    ctx_.mining_logger = mining_logger_.get();
    ctx_.mempool_logger = mempool_logger_.get();

    std::cout << "[DaemonApp] ✅ Per-service JSON loggers initialized:" << std::endl;
    std::cout << "[DaemonApp]   - wallet.log (structured JSON)" << std::endl;
    std::cout << "[DaemonApp]   - p2p.log (structured JSON)" << std::endl;
    std::cout << "[DaemonApp]   - mining.log (structured JSON)" << std::endl;
    std::cout << "[DaemonApp]   - mempool.log (structured JSON)" << std::endl;

    // Unified Log Aggregator: Create LoggerRouter for real-time log streaming
    std::cout << "[DaemonApp] Initializing unified log aggregator..." << std::endl;
    logger_router_ = std::make_unique<LoggerRouter>(datadir, 1000);  // 1000-entry ring buffer
    ctx_.logger_router = logger_router_.get();
    logger_router_->start();  // Start tailing log files in background thread
    std::cout << "[DaemonApp] ✅ Unified log aggregator started (LoggerRouter)" << std::endl;

    // v0.13.0.2 Step C: Load mempool from disk after startup recovery.
    if (ctx_.mempool) {
        auto mempool_service = std::dynamic_pointer_cast<MempoolService>(ctx_.mempool);
        if (mempool_service) {
            std::cout << "[DaemonApp] Loading mempool from disk..." << std::endl;

            auto pool_use = MempoolService::AcquirePoolUse(mempool_service);
            Mempool& mempool = pool_use->Pool();
            std::string mempool_path = mempool.getDefaultMempoolPath();

            // Get data directory for correct path
            if (ctx_.config) {
                auto config = std::dynamic_pointer_cast<ConfigService>(ctx_.config);
                if (config) {
                    mempool_path = config->DataDir() + "/mempool.dat";
                }
            }

            // Best effort load - revalidates all transactions against current policy
            if (mempool.loadFromDisk(mempool_path)) {
                std::cout << "[DaemonApp] ✅ Mempool loaded from " << mempool_path << std::endl;
            } else {
                std::cout << "[DaemonApp] ℹ️  Some saved payments were refused for now; they stay saved and are tried again" << std::endl;
            }
            mempool.keepSavedAt(mempool_path);
            // Peers that connected before the load were offered an empty list.
            if (ctx_.tx_relay) ctx_.tx_relay->OfferWaitingTxs("");
        }
    }

    started_ = true;
    if (!runtime_delivery_worker_ && !start_runtime_delivery()) return false;
    // Scheduled profiles install running mailbox consumers before core Start.
    // An early pass may correctly defer while the selected source is unavailable.
    // Wake again after core startup and mempool recovery, without certifying that
    // any consumer has caught up or waiting under a service/SQLite owner.
    runtime_delivery_worker_->CaptureWakeHandle().RequestReplay();
    if (pool_manager_runtime_)
        pool_manager_runtime_->CaptureMaintenanceWakeHandle().RequestReplay();
    std::cout << "[DaemonApp] Runtime recovery workers woken after core startup and mempool recovery" << std::endl;
    // The set-up pass on a brand-new folder ends as soon as its genesis records
    // are written. Opening RPC here let a client get an answer, or create a
    // wallet, and then lose the node until the real pass is up.
    if (fresh_store_bootstrap_only_) {
        std::cout << "[DaemonApp] Fresh-store set-up pass: external listeners stay closed" << std::endl;
        return true;
    }
    std::cout << "[DaemonApp] Startup recovery complete; starting external listeners..." << std::endl;

    if (ctx_.rpc) {
        std::cout << "[DaemonApp] Starting " << ctx_.rpc->Name() << "..." << std::endl;
        if (!ctx_.rpc->Start()) {
            std::cerr << "[DaemonApp] ❌ Failed to start " << ctx_.rpc->Name() << std::endl;
            Stop();
            return false;
        }
        std::cout << "[DaemonApp] ✅ " << ctx_.rpc->Name() << " started" << std::endl;
        startup::Progress("ready");
    } else {
        std::cerr << "[DaemonApp] ⚠️  RPC service unavailable during listener startup" << std::endl;
    }

    // ========================================================================
    // Phase 3D: Wallet event notifications — REMOVED synchronous path
    // ========================================================================
    // WalletManager::onBlockConnected was called synchronously on the ConnectTip
    // thread, but WalletManager has no mutex. This raced with the WalletWorker
    // background thread (catch-up scan), causing "double free or corruption".
    // All wallet notifications now route through WalletWorker exclusively:
    //   ConnectTip → notifyBlockConnected → WalletNotify::OnBlockConnected → WalletWorker
    // The registerWalletNotifier call has been removed.
    // ========================================================================

    // Phase 3F: Wire WebSocket subscription manager to context.
    // This depends on RPC startup because the HTTP/WebSocket server owns
    // g_subscriptions.
    ctx_.websocket_subscriptions = g_subscriptions;
    if (g_subscriptions) {
        std::cout << "[DaemonApp] ✅ WebSocket subscriptions wired to context" << std::endl;
    } else {
        std::cout << "[DaemonApp] ℹ️  WebSocket subscriptions not available (g_subscriptions is nullptr)" << std::endl;
    }

    // TODO Week 2: Wire RPC context for context-aware handlers
    // Once HttpRpcServer is integrated into RPCService, call:
    //
    // #include "daemon/rpc_context_wiring.h"
    // if (ctx_.rpc) {
    //     auto rpc_service = std::dynamic_pointer_cast<RPCService>(ctx_.rpc);
    //     if (rpc_service && rpc_service->GetHttpServer()) {
    //         if (!WireRpcContext(ctx_, rpc_service->GetHttpServer())) {
    //             std::cerr << "[DaemonApp] Warning: Failed to wire RPC context" << std::endl;
    //         }
    //     }
    // }

    // ═══════════════════════════════════════════════════════════════════════════
    // Stratum V1 Mining Server - REMOVED FROM DINEROD
    // ═══════════════════════════════════════════════════════════════════════════
    // Stratum is now a separate binary: dinero-stratum
    // This follows Bitcoin Core's multiprocess pattern (bitcoind / bitcoin-wallet)
    //
    // To run Stratum mining:
    //   1. Start dinerod normally
    //   2. Run: dinero-stratum --rpcport=20998 --stratumport=3333
    //
    // Benefits:
    //   - Security isolation (Stratum attack surface separated from consensus)
    //   - Deployment flexibility (run on different machine)
    //   - Resource isolation (Stratum threads don't compete with consensus)
    //   - Clean codebase (dinerod compiles without stratum dependencies)
    // ═══════════════════════════════════════════════════════════════════════════

    // ═══════════════════════════════════════════════════════════════════
    // Phase 3: Start gRPC Server (dev mode only)
    // Phase 5: Start Socket Wallet Server (always enabled)
    // ═══════════════════════════════════════════════════════════════════
    {
        #ifndef DISABLE_GRPC
        // Dev mode: Start gRPC server for fast iteration with rich tooling
        std::cout << "[DaemonApp] Starting gRPC server (dev mode)..." << std::endl;

        // Get dependencies from initialized services
        ChainDB* chain_db = ctx_.chainstate ? ctx_.chainstate->GetChainDB() : nullptr;
        Mempool* mempool_ptr = ctx_.mempool ? &ctx_.mempool->mempool() : nullptr;
        policy::FeeEstimator* fee_estimator = ctx_.mempool ? ctx_.mempool->getFeeEstimator().get() : nullptr;

        // Create and start gRPC server with wallet service
        grpc_server_ = std::make_unique<grpc_server::GrpcServer>(
            chain_db,
            ctx_.block_storage.get(),
            mempool_ptr,
            fee_estimator,
            &ctx_,   // DaemonContext for WalletService
            50052    // Using 50052 (50051 is stuck in LISTEN state)
        );

        if (grpc_server_->Start()) {
            std::cout << "[DaemonApp] ✅ gRPC server listening on " << grpc_server_->GetAddress() << " (dev mode)" << std::endl;
        } else {
            std::cerr << "[DaemonApp] ❌ Failed to start gRPC server" << std::endl;
            // Non-fatal - continue without gRPC (Lightning won't work but daemon can run)
        }
        #else
        std::cout << "[DaemonApp] gRPC server disabled (release mode: DINERO_RELEASE=ON)" << std::endl;
        #endif

        // Phase 5: Start socket wallet server (Lightning wire protocol)
        // Skip on iOS — TCP bind to localhost fails in app sandbox
#if defined(__APPLE__) && TARGET_OS_IPHONE
        std::cout << "[DaemonApp] Socket wallet server skipped (iOS)" << std::endl;
#else
        // SECURITY (F-CRIT-01, 2026-05-29): this socket serves private-key derivation
        // (GetSeed-derived Lightning/scriptPubKey keys) to ANY local client with NO
        // authentication. It is now opt-in and DISABLED by default. Lightning users must
        // set `wallet.socket.enable=true`. Do not re-enable by default without adding
        // authentication + a wallet-lock check on the key-derivation handlers.
        if (!(ctx_.config && ctx_.config->GetBool("wallet.socket.enable", false))) {
            std::cout << "[DaemonApp] Socket wallet server DISABLED (default; serves keys "
                         "unauthenticated). Set wallet.socket.enable=true to use Lightning." << std::endl;
        } else {
        std::cout << "[DaemonApp] Starting socket wallet server (wallet.socket.enable=true)..." << std::endl;

        // Construct socket address from configured port
        std::string socket_addr = "127.0.0.1:" + std::to_string(ctx_.wallet_socket_port);
        try {
            socket_wallet_server_ = std::make_unique<grpc_server::SocketWalletServer>(
                &ctx_,              // DaemonContext for WalletService
                socket_addr         // Socket address (configurable via CLI flag or env var)
            );

            if (socket_wallet_server_->Start()) {
                std::cout << "[DaemonApp] ✅ Socket wallet server listening on " << socket_wallet_server_->GetAddress()
                          << " (Bitcoin-style wire protocol)" << std::endl;
            } else {
                std::string startup_error = socket_wallet_server_->GetLastError();
                if (!startup_error.empty()) {
                    std::cerr << "[DaemonApp] ❌ Failed to start socket wallet server: "
                              << startup_error << std::endl;
                } else {
                    std::cerr << "[DaemonApp] ❌ Failed to start socket wallet server" << std::endl;
                }
                // Non-fatal - continue without socket server (Lightning won't work but daemon can run)
                socket_wallet_server_.reset();
            }
        } catch (const std::exception& e) {
            std::cerr << "[DaemonApp] ❌ Socket wallet server error: " << e.what() << " (non-fatal)" << std::endl;
            socket_wallet_server_.reset();
        }
        }  // end wallet.socket.enable opt-in guard (F-CRIT-01)
#endif
    }

    std::cout << "[DaemonApp] All services started successfully" << std::endl;

    return true;
}

struct CoreReopenReceipt::Data {
    std::shared_ptr<ReopenRpcGate> gate;
    std::shared_ptr<ReopenRpcGate::Pause> pause;
    std::unique_ptr<ReopenServiceFence> wallet_fence,pool_fence;
    std::unique_ptr<daemon::ReopenCandidateJournal> journal;
    std::string wallet_name;std::filesystem::path root;
    std::shared_ptr<const uint8_t> original_identity,replacement_identity;bool committed=false,resumed=false;
    std::optional<CoreReopenReceipt::Readmission> prepared;
    const std::thread::id thread=std::this_thread::get_id();
    Data(std::shared_ptr<ReopenRpcGate> g,std::shared_ptr<ReopenRpcGate::Pause> p)
        :gate(std::move(g)),pause(p?std::move(p):std::shared_ptr<ReopenRpcGate::Pause>(ReopenRpcGate::Begin(gate))){}
    void Check()const{if(thread!=std::this_thread::get_id())throw std::logic_error("Foreign Core reopen receipt");}
    void BeforeInit(const daemon::DatadirGuard& guard)const{
        Check();if(!committed||resumed||root!=guard.DataDir())throw std::logic_error("Core reopen root/phase mismatch");
        journal->ForEach(guard,[](const auto&){});journal->CheckPending(guard,wallet_name);
    }
    void Closed(const daemon::DatadirGuard& guard)const{
        BeforeInit(guard);pause->Check();
        if((original_identity&&original_identity.use_count()!=1)||
            (replacement_identity&&replacement_identity.use_count()!=1))
            throw std::logic_error("Core handoff still has live App readers");
    }
};
CoreReopenReceipt::CoreReopenReceipt(std::unique_ptr<Data> data):data_(std::move(data)){}
CoreReopenReceipt::~CoreReopenReceipt()=default;
std::shared_ptr<ReopenRpcGate> CoreReopenReceipt::Gate()const{data_->Check();return data_->gate;}
const std::string& CoreReopenReceipt::WalletName()const{data_->Check();return data_->wallet_name;}
const std::string& CoreReopenReceipt::CandidateJournal()const{data_->Check();return data_->journal->Name();}
void CoreReopenReceipt::CheckBeforeInit(const daemon::DatadirGuard& guard)const{
    data_->BeforeInit(guard);
}
ClosedCoreReopenIntent CoreReopenReceipt::ClosedForHandoff(const daemon::DatadirGuard& guard)const{
    data_->Closed(guard);const std::weak_ptr<Data> weak=data_;
    return ClosedCoreReopenIntent([weak](const daemon::DatadirGuard& root){
        const auto saved=weak.lock();if(!saved)throw std::logic_error("Expired Core handoff lifecycle intent");saved->Closed(root);
    },data_->wallet_name,data_->journal->Name());
}

std::unique_ptr<CoreReopenReceipt> DaemonApp::CloseForInternalReopen(
    const daemon::DatadirGuard& guard,std::shared_ptr<ReopenRpcGate::Pause> pause){
    std::lock_guard<std::recursive_mutex> lifecycle(close_reopen_mutex_);
    if(!started_||reopen_mempool_sealed_||!guard.IsHeld()||!locked_datadir_||
        *locked_datadir_!=guard.DataDir()||!ctx_.config||
        std::filesystem::path(ctx_.config->DataDir())!=guard.DataDir())
        throw std::logic_error("Core reopen requires the actual started locked root");
    if(pause){pause->Check();if(pause->gate_!=ctx_.reopen_rpc_gate)throw std::logic_error("Wrong Core reopen RPC gate");}
    auto receipt=std::unique_ptr<CoreReopenReceipt>(new CoreReopenReceipt(
        std::make_unique<CoreReopenReceipt::Data>(ctx_.reopen_rpc_gate,std::move(pause))));
    auto& saved=*receipt->data_;saved.original_identity=reopen_identity_;saved.root=guard.DataDir();
    {
        const auto wallet=std::dynamic_pointer_cast<WalletService>(ctx_.wallet);
        const auto pool=std::dynamic_pointer_cast<MempoolService>(ctx_.mempool);
        saved.wallet_fence=WalletService::FenceForReopen(wallet,std::chrono::seconds(30));
        saved.pool_fence=MempoolService::FenceForReopen(pool,std::chrono::seconds(30));
        saved.wallet_name=wallet->ReopenWalletName(*saved.wallet_fence);
        saved.journal=daemon::ReopenCandidateJournal::Capture(guard,pool,*saved.pool_fence);
        // Nothing above replaced an owner; failure aborts gates in reverse
        // order, with RPC LAST. After this irreversible point, abandon stays
        // paused. This private flag cannot be set from a decoded old journal.
        saved.journal->SelectForReopen(guard,saved.wallet_name,[&]{
            saved.pause->HoldClosed();saved.committed=true;
        });
        reopen_mempool_sealed_=true;
        saved.pool_fence->CommitToStop();saved.wallet_fence->CommitToStop();
        saved.pool_fence.reset();saved.wallet_fence.reset();
    }
    // Ordinary teardown still joins ALL validation/bridge/P2P/wallet readers.
    // No selected-chain/database/operation mutex is held while joining them.
    Stop();return receipt;
}

std::unique_ptr<CoreReopenReceipt> DaemonApp::PreparePendingReopen(
    const daemon::DatadirGuard& guard,const std::shared_ptr<ReopenRpcGate>& gate){
    std::lock_guard<std::recursive_mutex> lifecycle(close_reopen_mutex_);
    if(started_||chain_db_||ctx_.config||ctx_.chainstate||ctx_.wallet||ctx_.mempool||!gate||
        !guard.IsHeld()||!locked_datadir_||*locked_datadir_!=guard.DataDir())
        throw std::logic_error("Pending Core reopen requires a fresh App and actual locked root");
    std::string wallet;auto journal=daemon::ReopenCandidateJournal::OpenPending(guard,wallet);
    if(!journal)return {};
    // Audit before claiming a pause: a malformed file cannot steal a live
    // token, change its generation, or turn missing work into startup authority.
    std::shared_ptr<ReopenRpcGate::Pause> pause=gate->Allows(gate->Snapshot())?
        ReopenRpcGate::Begin(gate):ReopenRpcGate::Recover(gate);
    pause->HoldClosed();
    auto receipt=std::unique_ptr<CoreReopenReceipt>(new CoreReopenReceipt(
        std::make_unique<CoreReopenReceipt::Data>(gate,std::move(pause))));
    auto& saved=*receipt->data_;saved.journal=std::move(journal);saved.wallet_name=std::move(wallet);
    saved.root=guard.DataDir();saved.replacement_identity=reopen_identity_;saved.committed=true;
    ctx_.reopen_rpc_gate=gate;receipt->CheckBeforeInit(guard);return receipt;
}
void DaemonApp::BindClosedReopenBeforeInit(const daemon::DatadirGuard& guard,CoreReopenReceipt& receipt){
    std::lock_guard<std::recursive_mutex> lifecycle(close_reopen_mutex_);
    if(started_||chain_db_||ctx_.config||ctx_.chainstate||ctx_.wallet||ctx_.mempool||!services_.empty()||
        !guard.IsHeld()||!locked_datadir_||*locked_datadir_!=guard.DataDir())
        throw std::logic_error("Core reopen binding requires a fresh unused locked App");
    auto& saved=*receipt.data_;saved.Closed(guard);
    saved.replacement_identity=reopen_identity_;ctx_.reopen_rpc_gate=saved.gate;
}

CoreReopenReceipt::Readmission DaemonApp::PrepareReadmissionAfterInternalReopen(
    const daemon::DatadirGuard& guard,CoreReopenReceipt& receipt){
    std::lock_guard<std::recursive_mutex> lifecycle(close_reopen_mutex_);auto& saved=*receipt.data_;saved.Check();
    if(!started_||saved.original_identity==reopen_identity_||saved.resumed||ctx_.reopen_rpc_gate!=saved.gate||
        (saved.replacement_identity&&saved.replacement_identity!=reopen_identity_)||
        !locked_datadir_||*locked_datadir_!=saved.root||!ctx_.config||
        std::filesystem::path(ctx_.config->DataDir())!=saved.root)
        throw std::logic_error("Core reopen replacement is not ready");
    receipt.CheckBeforeInit(guard);saved.pause->Check();
    saved.prepared.reset();
    // A successful/partially completed preparation belongs to this App only.
    // Another replacement must recover the durable intent AFTER abandonment,
    // not steal this still-live receipt/pause or reuse its prepared pool view.
    saved.replacement_identity=reopen_identity_;
    const auto wallet=std::dynamic_pointer_cast<WalletService>(ctx_.wallet);
    if(!saved.wallet_name.empty()){
        auto use=WalletService::AcquireWalletUse(wallet);
        if(!use->Wallet().hasActiveWallet()||use->Wallet().getCurrentWalletName()!=saved.wallet_name)
            use->Wallet().open(saved.wallet_name); // Normal registry open, never seed replacement/unlock.
        wallet->EnsureRuntimeWalletBindings();
        if(use->Wallet().getCurrentWalletName()!=saved.wallet_name)throw std::runtime_error("Named wallet reopen failed");
    }
    const auto pool=std::dynamic_pointer_cast<MempoolService>(ctx_.mempool);
    if(!pool)throw std::runtime_error("Core reopen canonical pool unavailable");
    CoreReopenReceipt::Readmission result;result.candidates=saved.journal->Count();
    saved.journal->ForEach(guard,[&](const auto& candidate){
        const auto body=DecodeRelayTransaction(candidate.body,RelayTransactionReadMode::AvailableFamilies);
        auto accepted=TxAcceptResult::Rejected(TxRejectCode::UNAVAILABLE,"Reopen proof/body not yet admitted");
        if(!candidate.proof.empty())accepted=pool->SubmitProofBody(
            UtreexoTransactionPayload::Decode(candidate.proof,RelayTransactionReadMode::AvailableFamilies),TxOrigin::CORE_REOPEN);
        if(!accepted.accepted()&&accepted.code!=TxRejectCode::ALREADY_IN_MEMPOOL&&accepted.code!=TxRejectCode::ALREADY_IN_CHAIN)
            accepted=pool->SubmitBody(body,TxOrigin::CORE_REOPEN); // Same canonical validator, not cached validity.
        if(accepted.accepted()||accepted.code==TxRejectCode::ALREADY_IN_CHAIN){++result.resolved;return;}
        if(accepted.code==TxRejectCode::ALREADY_IN_MEMPOOL){
            auto use=MempoolService::AcquirePoolUse(pool);const auto present=use->Pool().getMempoolEntry(body.GetTxid().AsUint256());
            if(present&&present->tx.Serialize()==candidate.body){++result.resolved;return;}
        }
        ++result.retained; // Never delete unresolved bodies, dependencies or stale proofs.
    });
    if(result.candidates!=result.resolved+result.retained)throw std::logic_error("Core reopen inventory mismatch");
    // No archive or RPC resume here. The complete typed corpus remains the
    // selected durable fallback across a stop/exit before host publication.
    saved.prepared=result;
    return result;
}
void DaemonApp::PublishPreparedReadmission(CoreReopenReceipt& receipt,const std::function<void()>& publish){
    std::lock_guard<std::recursive_mutex> lifecycle(close_reopen_mutex_);auto& saved=*receipt.data_;saved.Check();
    if(!publish||!started_||!saved.prepared||saved.resumed||
        saved.replacement_identity!=reopen_identity_||ctx_.reopen_rpc_gate!=saved.gate)
        throw std::logic_error("Core reopen publication is not prepared for this running App");
    saved.pause->Check();
    publish(); // A throwing/aborted publication leaves the SAME gate HELD.
    saved.pause->Resume();saved.resumed=true;
}
void DaemonApp::FailClosedReopenPause(const std::shared_ptr<ReopenRpcGate::Pause>& pause){
    if(!pause)throw std::logic_error("Missing failed Core reopen pause");
    pause->HoldClosed();
}
void DaemonApp::ArchivePublishedReadmission(const daemon::DatadirGuard& guard,CoreReopenReceipt& receipt){
    std::lock_guard<std::recursive_mutex> lifecycle(close_reopen_mutex_);auto& saved=*receipt.data_;saved.Check();
    if(!started_||!saved.resumed||!saved.prepared||saved.replacement_identity!=reopen_identity_||
        !guard.IsHeld()||!locked_datadir_||*locked_datadir_!=guard.DataDir()||saved.root!=guard.DataDir())
        throw std::logic_error("Core reopen archive is not bound to the published App/root");
    if(!saved.prepared->retained)saved.journal->ArchivePending(guard,saved.wallet_name);
}
void DaemonApp::SelectClosedActivationForReopen(const daemon::DatadirGuard& guard,CoreReopenReceipt& receipt,
    std::shared_ptr<const consensus::HeaderChainSelector> headers,
    std::shared_ptr<const consensus::OrchardSnapshotSection> proof,const std::function<bool()>& cancelled){
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
    const auto closed=receipt.ClosedForHandoff(guard);closed.Check(guard);
    if(!headers||!proof)throw std::logic_error("Core activation handoff needs authenticated proof DATA");
    ChainWriteToken token;
    auto prepared=OrchardSnapshotStore::PrepareActivationHandoff(guard,token,std::move(headers),std::move(proof),cancelled);
    auto selected=OrchardSnapshotStore::SelectActivationHandoff(guard,closed,std::move(prepared),cancelled);
    if(!selected)throw std::runtime_error("Core activation handoff did not select its prepared root");
    // Close both read-only source reservations before normal replacement Init.
#else
    (void)guard;(void)receipt;(void)headers;(void)proof;(void)cancelled;
    throw std::runtime_error("Activation handoff unavailable without the Orchard runtime");
#endif
}
void DaemonApp::RecoverInterruptedActivationForReopen(const daemon::DatadirGuard& guard,CoreReopenReceipt& receipt,
    const std::function<bool()>& cancelled){
    const auto closed=receipt.ClosedForHandoff(guard);closed.Check(guard);
    const auto chain=guard.DataDir()/"blockchain";
    if(storage::OrchardHandoffControlsAbsent(chain))return;
    std::error_code error;const auto done=std::filesystem::symlink_status(chain/storage::OrchardHandoffCompleted,error);
    if(done.type()!=std::filesystem::file_type::not_found)return; // Normal completed-root Init still audits/refuses it.
    if(error&&error!=std::errc::no_such_file_or_directory)throw std::runtime_error("Core activation completion control unreadable");
    // Explicit durable intent, full cohort and immutable retained headers only.
    // Malformed partials and unmatched/missing intents still fail closed.
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
    auto selected=OrchardSnapshotStore::RecoverActivationHandoff(guard,closed,{},cancelled);
    if(!selected)throw std::runtime_error("Core activation handoff controls lack a recoverable selection");
#else
    (void)cancelled;
    throw std::runtime_error("Activation handoff recovery unavailable without the Orchard runtime");
#endif
}
CoreReopenReceipt::Readmission DaemonApp::ResumeAfterInternalReopen(
    const daemon::DatadirGuard& guard,CoreReopenReceipt& receipt){
    std::lock_guard<std::recursive_mutex> lifecycle(close_reopen_mutex_);
    // Never trust a previously prepared result: normal wallet binding and
    // canonical proof/body admission are repeated against the CURRENT owners.
    const auto result=PrepareReadmissionAfterInternalReopen(guard,receipt);auto& saved=*receipt.data_;
    // An unresolved corpus remains the sole pending intent for a later normal
    // admission attempt. Never replace it with a newer empty capture.
    if(!result.retained)saved.journal->ArchivePending(guard,saved.wallet_name);
    saved.pause->Resume();saved.resumed=true;return result;
}

void DaemonApp::Stop() {
    std::lock_guard<std::recursive_mutex> lifecycle(close_reopen_mutex_);
    // Free any thread parked on a test barrier so shutdown cannot block on
    // one waiting out its timeout.
    dinero::testing::BarriersAborted().store(true);
    if (!started_) {
        return;
    }

    // Exactly-once teardown: losers block until the winner finishes so no
    // caller ever proceeds past a live teardown (double-entry destroyed
    // services under a running sibling Stop on-device 2026-07-15 —
    // EXC_BAD_ACCESS in a libc++ hash table).
    if (!stop_gate_.TryEnter()) {
        return;
    }
    struct StopDoneGuard {
        StopGate& gate;
        ~StopDoneGuard() { gate.MarkDone(); }
    } stop_done_guard{stop_gate_};

    const auto shutdown_start = ShutdownClock::now();
    LogShutdownPhase("interrupting", shutdown_start, "DaemonApp::Stop entered");

    // The final archive check can hold selected-chain ownership. Ask it to
    // unwind before any notification detach or service stop waits for it.
    if (ctx_.chainstate) {
        ctx_.chainstate->RequestSnapshotImportStop();
        ctx_.chainstate->RequestBackgroundValidationStop();
    }

    // Requests to public Bitcoin servers (the swap code's) are given up now:
    // one in flight in a request handler or in the swap thread would
    // otherwise hold the stop for as long as a quiet server lets it.
    SwapService::InterruptForShutdown();

    // A replay may hold activation_mutex_ while walking old headers. Signal
    // its cancellation BEFORE detaching notifications, which needs that same
    // mutex; the later Stop() joins after the provider has been detached.
    if (runtime_delivery_worker_) {
        runtime_delivery_worker_->RequestStop();
        LogShutdownPhase("runtime_delivery_cancel_requested", shutdown_start,
                         "wallet replay cancellation signaled before selected ownership");
    }

    // Remove the daemon-owned handoff before joining either worker. These
    // tokens own only wake mailboxes, so removal cannot join under selected
    // ownership. Acquiring/releasing selected ownership happens inside setter.
    if (runtime_notifications_) {
        if (!ctx_.chainstate) std::terminate();
        ctx_.chainstate->setRuntimeBlockNotifications(nullptr);
        runtime_notifications_.reset();
        LogShutdownPhase("runtime_notifications_detached",shutdown_start,"typed notification provider removed");
    }

    // Stop and release the worker while its source, wallet and admission
    // dependencies are alive. Join outside all consumer and selected owners.
    // Prepared notification handoffs own only a stopped wake mailbox.
    if (runtime_delivery_worker_) {
        runtime_delivery_worker_->Stop();
        runtime_delivery_worker_.reset();
        LogShutdownPhase("runtime_delivery_stopped", shutdown_start, "durable delivery worker joined");
    }

    // Drain pool callbacks and maintenance while their raw daemon dependencies
    // are alive; retained RPC/chain manager handles cannot reopen payment calls.
    ClosePoolRuntime();
    LogShutdownPhase("pool_payments_closed", shutdown_start, "pool callbacks drained");

    // Close/drain raw-context vault dispatch while every daemon dependency is
    // still alive. No wallet/chain/service owner is held here. A reentrant
    // teardown contract violation cannot proceed into dangling callbacks.
    try {vault::CloseVaultRuntimeDispatch();}
    catch (...) {std::terminate();}

    // Join before P2P/chainstate callbacks can be torn down.
    if (ctx_.block_download) {
        ctx_.block_download->StopConvergenceDriver();
    }

    // Stop wallet notifications first so no additional wallet jobs are queued
    // while services are being torn down.
    try {
        WalletNotify::Shutdown();
    } catch (const std::exception& e) {
        std::cerr << "[DaemonApp] ⚠️  WalletNotify::Shutdown error: " << e.what() << std::endl;
    } catch (...) {
        std::cerr << "[DaemonApp] ⚠️  WalletNotify::Shutdown unknown error" << std::endl;
    }
    LogShutdownPhase("callbacks_flushed", shutdown_start, "wallet notifications shut down");

    // #377: stop the CSN validation worker before services tear down — a
    // drain step mid-teardown would race destroyed services.
    if (csn_drain_worker_) {
        csn_drain_worker_->Stop();
        std::cout << "[DaemonApp] ✅ CSN validation worker stopped" << std::endl;
    }

    std::cerr << "[DaemonApp] Stopping services..." << std::endl;

    // Shutdown per-service JSON loggers
    if (wallet_logger_) {
        wallet_logger_->shutdown();
        std::cout << "[DaemonApp] ✅ Wallet logger shutdown" << std::endl;
    }
    if (p2p_logger_) {
        p2p_logger_->shutdown();
        std::cout << "[DaemonApp] ✅ P2P logger shutdown" << std::endl;
    }
    if (mining_logger_) {
        mining_logger_->shutdown();
        std::cout << "[DaemonApp] ✅ Mining logger shutdown" << std::endl;
    }
    if (mempool_logger_) {
        mempool_logger_->shutdown();
        std::cout << "[DaemonApp] ✅ Mempool logger shutdown" << std::endl;
    }

    // Stop LoggerRouter (after loggers are shut down, before services)
    if (logger_router_) {
        logger_router_->stop();
        std::cout << "[DaemonApp] ✅ Unified log aggregator stopped" << std::endl;
    }

    // NOTE: Stratum server removed - use separate dinero-stratum binary

    // Phase 5: Stop socket wallet server (before stopping services it depends on)
    if (socket_wallet_server_) {
        std::cerr << "[DaemonApp] Stopping socket wallet server..." << std::endl;
        socket_wallet_server_->Stop();
        socket_wallet_server_.reset();
        std::cerr << "[DaemonApp] Socket wallet server stopped" << std::endl;
    }

    // Phase 3: Stop gRPC server (dev mode only, before stopping services it depends on)
    #ifndef DISABLE_GRPC
    if (grpc_server_) {
        std::cout << "[DaemonApp] Stopping gRPC server..." << std::endl;
        grpc_server_->Stop();
        grpc_server_.reset();
        std::cout << "[DaemonApp] ✅ gRPC server stopped" << std::endl;
    }
    #endif
    LogShutdownPhase("external_surfaces_stopped", shutdown_start, "direct external servers stopped");

    // v0.13.0.2 Step B: Save mempool to disk before shutdown
    // CRITICAL: Must happen BEFORE services stop (mempool needs to be operational)
    if (ctx_.mempool && !reopen_mempool_sealed_) {
        auto mempool_service = std::dynamic_pointer_cast<MempoolService>(ctx_.mempool);
        if (mempool_service) {
            std::cout << "[DaemonApp] Saving mempool to disk..." << std::endl;

            auto pool_use = MempoolService::AcquirePoolUse(mempool_service);
            Mempool& mempool = pool_use->Pool();
            std::string mempool_path = mempool.getDefaultMempoolPath();

            // Get data directory for correct path
            if (ctx_.config) {
                auto config = std::dynamic_pointer_cast<ConfigService>(ctx_.config);
                if (config) {
                    mempool_path = config->DataDir() + "/mempool.dat";
                }
            }

            // Best effort save - never blocks shutdown. A start that failed
            // before the file was read must not replace it with an empty pool.
            if (!mempool.keepsSaved()) {
                std::cout << "[DaemonApp] The saved mempool was not read in this run; it stays as it is" << std::endl;
            } else if (mempool.saveToDisk(mempool_path)) {
                std::cout << "[DaemonApp] ✅ Mempool saved to " << mempool_path << std::endl;
            } else {
                std::cout << "[DaemonApp] ⚠️  Mempool save failed (non-fatal)" << std::endl;
            }
        }
    }

    // ═══════════════════════════════════════════════════════════════════
    // Phase F.2: Persist mining restart state before shutdown
    // ═══════════════════════════════════════════════════════════════════
    //
    // Contract: E.3 - Restart Semantics
    // - CONFIG persists (mining address)
    // - STATE does not (mining enabled=false after restart)
    // - mining_was_active_before persists (for policy check)
    //
    // CRITICAL: Must happen BEFORE services stop (mining needs to be operational)
    // ═══════════════════════════════════════════════════════════════════

    if (ctx_.mining) {
        auto mining_service = std::dynamic_pointer_cast<MiningService>(ctx_.mining);
        if (mining_service) {
            std::cout << "[DaemonApp] Saving mining restart state..." << std::endl;

            // Capture current mining state (was mining active before shutdown?)
            bool was_mining = mining_service->isMiningEnabled();

            // Get data directory for correct path
            std::string mining_state_path = "mining_state.dat";
            if (ctx_.config) {
                auto config = std::dynamic_pointer_cast<ConfigService>(ctx_.config);
                if (config) {
                    mining_state_path = config->DataDir() + "/mining_state.dat";
                }
            }

            // Best effort save - never blocks shutdown
            try {
                std::ofstream file(mining_state_path, std::ios::binary);
                if (file.is_open()) {
                    // Simple binary format: 1 byte boolean
                    uint8_t state = was_mining ? 1 : 0;
                    file.write(reinterpret_cast<const char*>(&state), sizeof(state));
                    file.close();

                    std::cout << "[DaemonApp] ✅ Mining restart state saved: mining_was_active="
                              << (was_mining ? "true" : "false") << std::endl;
                } else {
                    std::cout << "[DaemonApp] ⚠️  Mining state save failed (non-fatal)" << std::endl;
                }
            } catch (const std::exception& e) {
                std::cout << "[DaemonApp] ⚠️  Mining state save error: " << e.what() << " (non-fatal)" << std::endl;
            }
        }
    }
    LogShutdownPhase("state_flushed", shutdown_start, "mempool and mining restart state persisted");

    if (ctx_.validation_queue) {
        if (ctx_.validation_queue->isRunning()) {
            std::cerr << "[DaemonApp] Stopping ValidationQueue..." << std::endl;
            ctx_.validation_queue->stop();
            std::cerr << "[DaemonApp] ValidationQueue stopped" << std::endl;
        }
        ctx_.validation_queue.reset();
    }

    if (ctx_.parallel_validator) {
        std::cerr << "[DaemonApp] Releasing ParallelBlockValidator..." << std::endl;
        ctx_.parallel_validator.reset();
    }

    // Stop in REVERSE order
    for (auto it = services_.rbegin(); it != services_.rend(); ++it) {
        std::cerr << "[DaemonApp] Stopping " << (*it)->Name() << "..." << std::endl;
        try {
            (*it)->Stop();
            std::cerr << "[DaemonApp] " << (*it)->Name() << " stopped" << std::endl;
        } catch (const std::exception& e) {
            std::cerr << "[DaemonApp] Exception while stopping " << (*it)->Name()
                      << ": " << e.what() << std::endl;
        } catch (...) {
            std::cerr << "[DaemonApp] Unknown exception while stopping " << (*it)->Name() << std::endl;
        }
    }
    LogShutdownPhase("workers_joined", shutdown_start, "all registered services stopped");

    // RPC and notification producers have stopped. Release the vault's
    // canonical-read callbacks before the daemon context is destroyed.
    try {
        vault::ShutdownVaultRuntime();
    } catch (const std::exception& e) {
        std::cerr << "[DaemonApp] Vault shutdown error: " << e.what() << std::endl;
    } catch (...) {
        std::cerr << "[DaemonApp] Unknown vault shutdown error" << std::endl;
    }

    // Clear singleton AFTER all services stopped (not before)
    // so service destructors can still access DaemonContext if needed.
    DaemonContext::setInstance(nullptr);
    std::cout << "[DaemonApp] DaemonContext singleton cleared" << std::endl;
    LogShutdownPhase("objects_reset", shutdown_start, "daemon context singleton cleared");

    started_ = false;
    LogShutdownPhase("shutdown_complete", shutdown_start, "DaemonApp::Stop finished");
    std::cout << "[DaemonApp] All services stopped" << std::endl;
}

} // namespace dinero
