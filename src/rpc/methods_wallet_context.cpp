#include "daemon/services/runtime_replay_retry.h"
#include "rpc/wallet_request_dispatch.h"
#include "daemon/mempool_wallet_view.h"
#include "pending_public.h"
#include "storage/chain_db_wallet_view.h"
/**
 * Wallet RPC Methods - Context-Aware (Week 2 Migration)
 *
 * This file migrates all 39 wallet RPC methods from legacy globals to DaemonContext.
 * Compare with methods_wallet.cpp to see the difference.
 *
 * OLD PATTERN (legacy):
 *   extern std::unique_ptr<WalletManager> g_wallet_manager;
 *   double balance = dinero::legacy::g_wallet_manager()->getBalance().confirmed;
 *
 * NEW PATTERN (context-aware):
 *   auto wallet = ctx.daemon->wallet;
 *   double balance = wallet->get().getBalance().confirmed;
 *
 * Benefits:
 * - No dependency on global variables
 * - Testable with mock wallet services
 * - Clear dependency tracking
 * - Thread-safe service access
 */

#include "din_json.h"
#include "rpc/caller_path.h"
#include "rpc/rpc_registry.h"
#include "rpc/orchard_account_rpc.h"
#include "rpc/proof_bundle_consistency.h"
#include "rpc/amount_parser.h"
#include "rpc/legacy_transparent_freshness.h"
#include "daemon/daemon_context.h"
#include "daemon/services/wallet_service.h"
#include "daemon/services/chainstate_service.h"
#include "daemon/config.h"
#include "daemon/services/mempool_service.h"
#include "daemon/interfaces/tx_ingress.h"
#include "wallet/wallet_manager.h"
#include "wallet/shielded_wallet_ops.h"
#include "wallet/runtime_wallet_balance.h"
#if DINERO_WALLET_RAW_ORCHARD
#include "wallet/runtime_ordinary_tip.h"
#include "wallet/orchard_held_coins.h"
#include "orchard_transaction.h"
#endif
#include "wallet/hd_wallet.h"
#include "wallet/wallet_transaction_signer.h"
#include "util/hex.h"
#include "wallet/transaction_builder.h"  // Phase 33: Transaction building
#include "consensus/utreexo_maturity_leaf_activation.h"
#include <iostream>  // For std::cerr debug logging
#include "wallet/unsigned_tx_builder.h"   // v0.14.0: Unsigned TX construction
#include "wallet/transaction_signer.h"    // v0.14.0: Transaction signing (Taproot, PSBT, HW wallet ready)
#include "wallet/wallet_key_provider.h"   // Phase 10: hybrid ECDSA + v7 P2MR provider
#include "wallet/v7_p2mr_store.h"         // Phase 10: P2MR SQLite store
#include "wallet/restore_recovery.h"       // lasting restore status
#include "consensus/pq/p2mr_consensus.h"  // Phase 10: IsP2MRScript
#include "consensus/covenants.h"          // PrecomputedTransactionData
#include "consensus/script_validation.h"  // canonical completion validation
#include "consensus/script_interpreter.h" // Phase 10: SignatureHashTaproot, ScriptExecutionContext
#include "wallet/p2mr_address.h"          // Phase 10: DecodeP2MRAddress for address validation
#include "address/addr_codec.h"           // Taproot/bech32m-aware validateaddress decode
#include <openssl/crypto.h>               // Phase 10: OPENSSL_cleanse
#include <cstring>                        // Phase 10: std::memcpy for master key stamp
#include "wallet/coin_selection.h"        // Phase 1.1: Frozen coin selection engine
#include "wallet/canonical_wallet_utxo.h" // Phase M.3: Canonical UTXO type
#include "wallet/transaction.h"           // STEP 2: Transaction construction
#include "mempool/mempool.h"              // STEP 2: Mempool policy testing
#include "storage/archival_block_reader.h"
#include "mempool/fee_estimator.h"        // Phase 35.1: Fee introspection
#include "external/bech32/bech32.hpp"     // STEP 2: Address decoding
#include "storage/chain_db.h"             // STEP 2: ChainDB for UTXO lookups
#include "storage/chain_direct.h"         // For GetBlockHash()
#include "primitives/uint256.h"           // Phase M.0: uint256 type
#include "consensus/outpoint.h"           // Phase M.0: OutPoint type
#include "consensus/coin_type.h"

using dinero::uint256;                    // Phase M.0: Make uint256 available without namespace prefix
using dinero::OutPoint;                   // Phase M.0: Make OutPoint available without namespace prefix
#include "wallet/psbt.h"                  // Phase 33: PSBT support
#include "common/logger.h"
#include "common/ilogger.h"
#include "daemon/rpc/wallet_gui_handlers.h"
#include "daemon/rpc/wallet_import_handlers.h"  // Phase W.1.1: For RpcImportMnemonic
#include "src/core/rpc/wallet_descriptor_rpc_handlers.h"  // Phase 1: Descriptor wallet RPCs
#include "address/addr_codec.h"
#include "consensus/chainparams.h"
#include "wallet/wallet_paths.h"
#include "consensus/utreexo_accumulator.h"
#include "rpc/methods_utreexo.h"
#include "rpc/wallet_sync_aggregator.h"
#include "assets/asset_registry.h"       // Phase 33.6: Multi-asset balance
#include "wallet/wallet_sync_status.h"
#include "external/bech32/bech32.hpp"    // Bech32 address decoding
#include <memory>
#include <sstream>
#include <atomic>
#include <cstdlib>
#include <iomanip>
#include <algorithm>
#include <cmath>
#include "consensus/limits.h"
#include <cctype>
#include <limits>
#include <map>
#include <set>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <fstream>
#include <filesystem>
#include <chrono>
#include <thread>
#include <ctime>
#include <random>

// Forward declarations for cross-handler delegation.
din::Json rpc_context_wallet_dumpwallet(const ExecutionContext& ctx, const din::Json& params);
din::Json rpc_context_wallet_rescanblockchain(const ExecutionContext& ctx, const din::Json& params);
static bool RestoreRunning(const std::string& name);  // lasting restore status, defined below
static bool RecoverRestoreP2MR(const ExecutionContext& ctx, din::Json& result, const din::Json& params,
                               const std::string& name, const std::function<bool()>& rescan);
namespace din {
din::Json rpc_getaddressbalance(const ExecutionContext& ctx, const din::Json& params);
din::Json rpc_getaddresshistory(const ExecutionContext& ctx, const din::Json& params);
din::Json rpc_getaddressbatch(const ExecutionContext& ctx, const din::Json& params);
}

namespace {
static dinero::StatusOr<dinero::Block> ReadWalletRpcBlock(
    dinero::ChainstateService* chainstate,
    dinero::ChainDB* chain_db,
    dinero::BlockStorage* block_storage,
    const uint256& block_hash)
{
    if (chainstate) {
        return chainstate->getBlockByHash(block_hash);
    }
    if (chain_db) {
        return dinero::storage::ReadArchivalBlock(*chain_db, block_storage, block_hash);
    }
    return dinero::Status::Internal;
}

std::string BuildStandardDerivationPath(uint32_t purpose, int account, int change, int index) {
    return "m/" + std::to_string(purpose) + "'/" +
           std::to_string(dinero::consensus::DINERO_COIN_TYPE) + "'/" +
           std::to_string(account) + "'/" +
           std::to_string(change) + "/" +
           std::to_string(index);
}

// AddressRowIsTaproot — authoritative taproot test for an address row. Decodes
// the address as bech32m (witness version 1 = P2TR) instead of the old
// string-prefix shortcut (rfind("din1p")), which guessed the type from the
// encoding char — the same fragile pattern that previously mis-handled taproot.
// Honors the explicit stored type first, then falls back to a real decode.
bool AddressRowIsTaproot(const dinero::AddressRow& addr_row) {
    if (addr_row.type == "p2tr" || addr_row.type == "taproot") {
        return true;
    }
    const auto info = dinero::DecodeWitnessAddress(
        addr_row.address, dinero::HrpForActiveNetworkRef());
    return info.is_valid && info.witness_version == 1;
}

// ─────────────────────────────────────────────────────────────────────────────
// RefuseIfSafeMode — safe-mode gate for all send/spend handlers.
// Spec: docs/design/assumeutxo-fatal-state-machine.md, Fatal Mismatch
// Semantics §3: "Stop accepting new foreground wallet/payment/mining decisions
// that depend on the assumed state."
//
// Returns true when safe mode is active and result["error"] has been set.
// MUST be invoked as the very first statement in each gated handler (before any
// wallet-availability, params, or balance checks) so the refusal fires even
// with no active wallet and zero balance.
// ─────────────────────────────────────────────────────────────────────────────
static bool RefuseIfSafeMode(const ExecutionContext& ctx, din::Json& result) {
    if (!ctx.daemon || !ctx.daemon->chainstate) return false;
    auto cs = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
    if (cs && cs->IsInSafeMode()) {
        result["error"] = "disabled while node is in safe mode: " + cs->GetSafeModeReason();
        result["safe_mode"] = true;
        return true;
    }
    return false;
}

struct RescanReadiness {
    bool ok;
    std::string reason;
    std::string error_code;
};

RescanReadiness CheckRescanReadiness(const std::shared_ptr<dinero::ChainstateService>& chainstate) {
    if (!chainstate) {
        return {false, "Chainstate service not available"};
    }

    // A v3 full-archive index is metadata only. Its wallet history must be
    // restored by the authenticated runtime route, never a legacy rescan.
    // This applies before, during, and after transparent wallet enrollment.
    if (chainstate->HasFullArchiveWalletIndexV3()) {
        return {false, "Full-archive v3 wallet source requires authenticated wallet recovery; legacy rescan is unavailable",
                "wallet_v3_legacy_rescan_unavailable"};
    }

    if (chainstate->IsInSafeMode()) {
        return {false, "Rescan blocked while node is in safe mode: " + chainstate->GetSafeModeReason()};
    }

    auto* utxo_index = chainstate->utxoIndex();
    if (!utxo_index) {
        return {false, "Rescan blocked: UTXO index unavailable"};
    }

    const auto reorg_marker = utxo_index->GetMetadata("reorg_in_progress");
    if (reorg_marker.has_value() && !reorg_marker->empty()) {
        return {
            false,
            "Rescan blocked: chain reorganization is currently in progress (marker=" + *reorg_marker + ")"
        };
    }

    const auto last_error = utxo_index->GetMetadata("activation_last_error");
    if (last_error.has_value() && !last_error->empty()) {
        uint64_t streak = 1;
        if (const auto streak_meta = utxo_index->GetMetadata("activation_failure_streak")) {
            try {
                streak = std::stoull(*streak_meta);
            } catch (...) {
                streak = 1;
            }
        }

        bool recent_failure = true;
        if (const auto ts_meta = utxo_index->GetMetadata("activation_last_error_time")) {
            try {
                const auto ts = static_cast<uint64_t>(std::stoull(*ts_meta));
                const auto now = static_cast<uint64_t>(std::time(nullptr));
                if (now >= ts) {
                    // Fail fast only for recent instability to avoid stale permanent blocks.
                    recent_failure = (now - ts) <= 600;
                }
            } catch (...) {
                recent_failure = true;
            }
        }

        if (recent_failure && streak > 0) {
            return {
                false,
                "Rescan blocked due to recent chain activation failure: " + *last_error +
                ". Resolve reorg/connect-tip instability first."
            };
        }
    }

    return {true, ""};
}

bool WalletUtxoIsPresentInLiveUtreexoForest(
    const dinero::WalletManager::WalletUTXO& utxo,
    const std::shared_ptr<dinero::ChainstateService>& chainstate,
    std::string* reason = nullptr)
{
    if (!chainstate) {
        return true;
    }

    auto* forest = chainstate->utreexoForest();
    if (!forest) {
        return true;
    }

    if (utxo.txid.empty() || utxo.script_pubkey.empty()) {
        if (reason) {
            *reason = "missing txid or scriptPubKey";
        }
        return false;
    }

    try {
        dinero::uint256 txid_u256 = dinero::uint256::FromHexUnsafe(utxo.txid);
        std::vector<uint8_t> script_pubkey;
        script_pubkey.reserve(utxo.script_pubkey.size() / 2);
        for (size_t i = 0; i + 1 < utxo.script_pubkey.size(); i += 2) {
            script_pubkey.push_back(static_cast<uint8_t>(
                std::stoi(utxo.script_pubkey.substr(i, 2), nullptr, 16)));
        }

        const auto leaf_hash = dinero::consensus::HashUTXOForCreationHeight(
            txid_u256,
            utxo.vout,
            static_cast<uint64_t>(utxo.amount_una),
            script_pubkey,
            utxo.height,
            utxo.is_coinbase);

        bool leaf_present;
        {
            // Tight shared lock around the single structural read (audit: forest UAF).
            auto forest_lock = chainstate->GetConsensusUTXOSet()->LockForestShared();
            leaf_present = forest->findLeafPosition(leaf_hash).has_value();
        }
        if (!leaf_present) {
            if (reason) {
                *reason = "leaf missing from live Utreexo forest";
            }
            return false;
        }

        return true;
    } catch (const std::exception& e) {
        if (reason) {
            *reason = std::string("leaf check failed: ") + e.what();
        }
        return false;
    }
}

std::string ToLowerCopy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string NormalizeWalletTxType(const dinero::WalletManager::TransactionInfo& tx) {
    const std::string category = ToLowerCopy(tx.category);

    if (category == "shield" || category == "shielded") {
        return "shield";
    }
    if (category == "unshield" || category == "unshielded") {
        return "unshield";
    }
    if (tx.is_coinbase || category == "generate" || category == "mining" ||
        category == "coinbase" || category == "immature") {
        return "mined";
    }
    if (category == "confsend" || category == "send" || tx.amount < 0.0) {
        return "sent";
    }
    if (category == "confreceive" || category == "receive" || tx.amount >= 0.0) {
        return "received";
    }
    return category.empty() ? "unknown" : category;
}

std::string WalletCategoryToPrivacyFlow(const std::string& raw_category) {
    const std::string category = ToLowerCopy(raw_category);
    if (category == "shield" || category == "shielded") {
        return "shield";
    }
    if (category == "unshield" || category == "unshielded") {
        return "unshield";
    }
    if (category == "confsend" || category == "confreceive" || category == "ct_transfer") {
        return "ct_transfer";
    }
    return "transparent";
}

bool WalletCategoryHasConfidentialActivity(const std::string& raw_category) {
    return WalletCategoryToPrivacyFlow(raw_category) != "transparent";
}

void PopulateWalletHistoryMetadata(din::Json& tx_obj,
                                   const dinero::WalletManager::TransactionInfo& tx) {
    const std::string privacy_flow = WalletCategoryToPrivacyFlow(tx.category);
    tx_obj["privacy_flow"] = privacy_flow;
    tx_obj["classification"] = privacy_flow;
    tx_obj["has_confidential_activity"] = privacy_flow != "transparent";
    tx_obj["amount_hidden"] = false;
    if (tx.expired) tx_obj["status"] = "Expired";
}

std::string BytesToHex(const std::vector<uint8_t>& bytes) {
    std::ostringstream stream;
    stream << std::hex << std::setfill('0');
    for (uint8_t byte : bytes) {
        stream << std::setw(2) << static_cast<int>(byte);
    }
    return stream.str();
}

void AppendWalletProofRootsSnapshot(din::Json& result,
                                    const dinero::consensus::UtreexoForest& forest) {
    const auto roots = forest.getRoots();
    const uint64_t num_leaves = forest.getNumLeaves();

    din::Json roots_array = din::arr();
    for (const auto& root : roots) {
        roots_array.append(BytesToHex(root));
    }

    result["stump_num_leaves"] = static_cast<Json::Int64>(num_leaves);
    result["stump_roots"] = roots_array;
    result["num_leaves"] = static_cast<Json::Int64>(num_leaves);
    result["num_roots"] = static_cast<Json::Int64>(roots.size());
    result["roots"] = roots_array;
}

template <typename OutputLike>
void PopulateWalletOutputDisplay(din::Json& output_obj, const OutputLike& output) {
    output_obj["is_confidential"] = output.is_confidential;
    output_obj["amount_hidden"] = output.is_confidential;
    if (output.is_confidential) {
        output_obj["display_amount"] = "confidential";
        output_obj["commitment"] = BytesToHex(output.commitment);
        output_obj["range_proof_bytes"] = static_cast<Json::UInt64>(output.range_proof.size());
        output_obj["nonce_bytes"] = static_cast<Json::UInt64>(output.nonce.size());
    } else {
        output_obj["value"] = static_cast<double>(output.value.GetUna()) / 1e8;
        output_obj["display_amount"] = static_cast<double>(output.value.GetUna()) / 1e8;
    }
}

bool ParseWalletTxTypeFilter(const din::Json& value, std::string& canonical_type) {
    if (!value.is<std::string>()) {
        return false;
    }

    const std::string normalized = ToLowerCopy(value.as<std::string>());
    if (normalized.empty() || normalized == "all" || normalized == "*" || normalized == "any") {
        canonical_type = "all";
        return true;
    }
    if (normalized == "sent" || normalized == "send") {
        canonical_type = "sent";
        return true;
    }
    if (normalized == "received" || normalized == "receive") {
        canonical_type = "received";
        return true;
    }
    if (normalized == "mined" || normalized == "mine" || normalized == "mining" ||
        normalized == "generate" || normalized == "generated" || normalized == "coinbase" ||
        normalized == "immature") {
        canonical_type = "mined";
        return true;
    }
    if (normalized == "payments") {  // everything but block rewards
        canonical_type = "payments";
        return true;
    }
    if (normalized == "shield" || normalized == "shielded") {
        canonical_type = "shield";
        return true;
    }
    if (normalized == "unshield" || normalized == "unshielded") {
        canonical_type = "unshield";
        return true;
    }

    return false;
}

bool ParseVoutParam(const din::Json& value, uint32_t& out_vout) {
    if (value.isUInt()) {
        out_vout = value.asUInt();
        return true;
    }
    if (value.isInt()) {
        int v = value.asInt();
        if (v >= 0) {
            out_vout = static_cast<uint32_t>(v);
            return true;
        }
    }
    return false;
}

bool ParseUtxoRefParams(const din::Json& params, std::string& txid, uint32_t& vout, size_t& consumed, std::string& error) {
    consumed = 0;
    error.clear();

    if (params.empty() || !params[0].is<std::string>()) {
        error = "Invalid UTXO identifier";
        return false;
    }

    std::string first_param = params[0].as<std::string>();
    size_t colon_pos = first_param.find(':');

    if (colon_pos != std::string::npos) {
        try {
            txid = first_param.substr(0, colon_pos);
            vout = static_cast<uint32_t>(std::stoul(first_param.substr(colon_pos + 1)));
            consumed = 1;
            return true;
        } catch (const std::exception&) {
            error = "Invalid UTXO identifier";
            return false;
        }
    }

    if (params.size() < 2 || !ParseVoutParam(params[1], vout)) {
        error = "Invalid UTXO identifier";
        return false;
    }

    txid = first_param;
    consumed = 2;
    return true;
}

std::string ExtractRpcErrorMessage(const din::Json& rpc_result) {
    if (!rpc_result.isMember("error")) {
        return "unknown error";
    }

    const din::Json& error = rpc_result["error"];
    if (error.isString()) {
        return error.asString();
    }
    if (error.isObject() && error.isMember("message") && error["message"].isString()) {
        return error["message"].asString();
    }
    return error.toStyledString();
}

const din::Json* ResolveProofObject(const din::Json& value) {
    if (!value.isObject()) {
        return nullptr;
    }
    if (value.isMember("utreexo_proof") && value["utreexo_proof"].isObject()) {
        return &value["utreexo_proof"];
    }
    if (value.isMember("proof") && value["proof"].isObject()) {
        return &value["proof"];
    }
    return &value;
}

bool IsBatchProofShape(const din::Json& proof_obj) {
    return proof_obj.isObject() &&
           proof_obj.isMember("siblings") &&
           proof_obj["siblings"].isArray() &&
           proof_obj.isMember("position") &&
           proof_obj.isMember("num_leaves");
}

std::string MakeUtxoKey(const std::string& txid, uint32_t vout) {
    return txid + ":" + std::to_string(vout);
}

uint64_t ParseUnsignedUnaField(const din::Json& value) {
    if (value.isUInt64()) {
        return value.asUInt64();
    }
    if (value.isUInt()) {
        return static_cast<uint64_t>(value.asUInt());
    }
    if (value.isInt64()) {
        return value.asInt64() > 0 ? static_cast<uint64_t>(value.asInt64()) : 0;
    }
    if (value.isInt()) {
        return value.asInt() > 0 ? static_cast<uint64_t>(value.asInt()) : 0;
    }
    if (value.isDouble()) {
        return value.asDouble() > 0.0 ? static_cast<uint64_t>(value.asDouble()) : 0;
    }
    if (value.isString()) {
        try {
            return static_cast<uint64_t>(std::stoull(value.asString()));
        } catch (...) {
            return 0;
        }
    }
    return 0;
}

int64_t ParseSignedUnaField(const din::Json& value) {
    if (value.isInt64()) {
        return value.asInt64();
    }
    if (value.isInt()) {
        return static_cast<int64_t>(value.asInt());
    }
    if (value.isUInt64()) {
        const auto unsigned_value = value.asUInt64();
        return unsigned_value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())
            ? std::numeric_limits<int64_t>::max()
            : static_cast<int64_t>(unsigned_value);
    }
    if (value.isUInt()) {
        return static_cast<int64_t>(value.asUInt());
    }
    if (value.isDouble()) {
        return static_cast<int64_t>(value.asDouble());
    }
    if (value.isString()) {
        try {
            return std::stoll(value.asString());
        } catch (...) {
            return 0;
        }
    }
    return 0;
}

uint64_t ApplySignedUnaDelta(uint64_t base, int64_t delta) {
    if (delta >= 0) {
        return base + static_cast<uint64_t>(delta);
    }

    const auto abs_delta = static_cast<uint64_t>(-(delta + 1)) + 1;
    return base >= abs_delta ? (base - abs_delta) : 0;
}

struct SnapshotScopedAddressEntry {
    std::string address;
    din::Json metadata;
};

std::vector<SnapshotScopedAddressEntry> ParseScopedSnapshotAddresses(const din::Json& params) {
    std::vector<SnapshotScopedAddressEntry> results;
    std::set<std::string> seen;

    if (!params.isObject() || !params.isMember("addresses") || !params["addresses"].isArray()) {
        return results;
    }

    for (const auto& entry : params["addresses"]) {
        std::string address;
        din::Json metadata;

        if (entry.isString()) {
            address = entry.asString();
            metadata["address"] = address;
        } else if (entry.isObject() && entry.isMember("address") && entry["address"].isString()) {
            address = entry["address"].asString();
            metadata = entry;
        } else {
            continue;
        }

        if (address.empty()) {
            continue;
        }

        const auto normalized = ToLowerCopy(address);
        if (!seen.insert(normalized).second) {
            continue;
        }

        if (!metadata.isMember("address")) {
            metadata["address"] = address;
        }
        results.push_back({address, metadata});
    }

    return results;
}
}  // namespace

// ═══════════════════════════════════════════════════════════════
// CONTEXT-AWARE WALLET RPC HANDLERS (Week 2 Pattern)
// ═══════════════════════════════════════════════════════════════

/**
 * wallet.getbalance - Get wallet balance
 *
 * OLD: dinero::legacy::g_wallet_manager()->getBalance()
 * NEW: ctx.daemon->wallet->get().getBalance()
 */
static din::Json ReservationAmount(const std::optional<double>& value) {
    return value ? din::Json(*value) : din::Json(Json::nullValue);
}
static const char* ReservationStatusName(dinero::WalletManager::ReservationStatus status) {
    switch (status) {
        case dinero::WalletManager::ReservationStatus::Authenticated: return "authenticated";
        case dinero::WalletManager::ReservationStatus::UnlockRequired: return "unlock_required";
        case dinero::WalletManager::ReservationStatus::Untracked: return "untracked";
    }
    throw std::logic_error("Unknown reservation status");
}

// A current compact proof tuple and Orchard-only delivery cannot authenticate
// stale ordinary UTXOs. This is an explicit unsupported-source refusal, not a
// failed mixed-recovery fallback or a baseline reader that creates identity or
// schema. Other source compositions retain their existing behavior; absence of
// this refusal is NOT a newly earned readiness certificate.
static std::optional<din::Json> ImportedRuntimeBalanceRefusal(const ExecutionContext& ctx) {
    if (!ctx.daemon || !ctx.daemon->chainstate) return std::nullopt;
    const auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
    if (!source) throw std::runtime_error("Wallet balance source owner unavailable");
    if (!source->requiresImportedRuntimeBalanceReconciliation()) return std::nullopt;
    din::Json refusal;
    refusal["error"] = "Current imported-source mixed wallet balance unavailable; ordinary/index baseline reconciliation required";
    refusal["error_code"] = "wallet_balance_not_current";
    refusal["retryable"] = true;
    return refusal;
}

// A completed transparent-only migration has a durable wallet height and a
// typed ordinary-delivery receipt. Neither alone proves that the amount is
// current: the selected chain can move before its wallet delivery catches up.
// Capture selected state outside wallet ownership on both sides of the read.
class LegacyBalanceNotCurrent final : public std::runtime_error {
public:
    LegacyBalanceNotCurrent() : std::runtime_error(
        "Legacy transparent wallet is catching up to the selected chain") {}
    // Not a catch-up: a full-archive v2 legacy wallet that only the offline
    // v3 upgrade can migrate. Callers must not retry it.
    struct UpgradeRequired {};
    explicit LegacyBalanceNotCurrent(UpgradeRequired) : std::runtime_error(
        dinero::WalletManager::kLegacyWalletV3UpgradeRequired), upgrade_required(true) {}
    // Not a catch-up either: chainstate refused this wallet's legacy recovery
    // because the node is not a full-archive source, so it can never catch
    // up here. Callers must not retry it.
    struct RequiresFullArchive {};
    explicit LegacyBalanceNotCurrent(RequiresFullArchive) : std::runtime_error(
        dinero::WalletManager::kLegacyWalletRequiresFullArchive), requires_full_archive(true) {}
    // The same for a wallet that a snapshot-started node cannot serve next to
    // the one it already serves.
    struct SecondOnSnapshot {};
    explicit LegacyBalanceNotCurrent(SecondOnSnapshot) : std::runtime_error(
        dinero::WalletManager::kSecondWalletOnSnapshotNode), requires_full_archive(true) {}
    // Not a catch-up: a full-archive v3 node cannot enroll this wallet until
    // the user unlocks it (enrollment needs the seed). Retrying alone never
    // clears it.
    // #939: an Orchard-owner wallet that the native v3 route cannot serve
    // (NativeV3Enrollable() is false). Unlocking or retrying never clears it.
    struct NativeUnsupported {};
    explicit LegacyBalanceNotCurrent(NativeUnsupported) : std::runtime_error(
        dinero::WalletManager::kNativeWalletUnsupportedOnV3), native_unsupported(true) {}
    struct UnlockRequired {};
    explicit LegacyBalanceNotCurrent(UnlockRequired) : std::runtime_error(
        dinero::WalletManager::kWalletUnlockRequiredForV3Enrollment), unlock_required(true) {}
    // Not a catch-up: this tip proves the legacy wallet's rows can never
    // reconcile (history not on this chain, or sends that never confirmed).
    // Chainstate re-checks when the tip moves; retrying the RPC alone does not.
    explicit LegacyBalanceNotCurrent(const dinero::WalletManager::LegacyReconcileRefusal& refusal)
        : std::runtime_error(refusal.Message()),
          history_unprovable(refusal.kind ==
              dinero::WalletManager::LegacyReconcileRefusal::Kind::HistoryNotOnChain),
          unconfirmed_sends(refusal.kind ==
              dinero::WalletManager::LegacyReconcileRefusal::Kind::UnconfirmedSends) {}
    bool upgrade_required = false;
    bool requires_full_archive = false;
    bool unlock_required = false;
    bool native_unsupported = false;
    bool history_unprovable = false;
    bool unconfirmed_sends = false;
    // Optional detail for the plain catch-up: "node_behind" or "rows_above_tip".
    std::string wait_reason;
};

template <typename Read>
static auto ReadWithCurrentLegacyTransparentTip(
    const ExecutionContext& ctx, const std::shared_ptr<dinero::WalletService>& service,
    Read&& read) {
    auto use = dinero::WalletService::AcquireWalletUse(service);
    auto& wallet = use->Wallet();
    dinero::WalletManager::LegacyTransparentState state;
    std::optional<uint32_t> unenrolled_scan_height;
    std::string selected_name;
    uint64_t session = 0;
    bool native_unservable = false;
    {
        auto lease = wallet.AcquireDatabaseLease();
        if (lease->WalletName().empty() ||
            (!ctx.walletName.empty() && ctx.walletName != lease->WalletName()))
            throw std::runtime_error("Balance wallet ownership unavailable");
        selected_name = lease->WalletName();
        session = lease->Session();
        if (lease->LegacyV3UpgradeRequired())
            throw LegacyBalanceNotCurrent(LegacyBalanceNotCurrent::UpgradeRequired{});
        if (lease->SecondWalletOnSnapshotNode())
            throw LegacyBalanceNotCurrent(LegacyBalanceNotCurrent::SecondOnSnapshot{});
        if (wallet.LegacyRecoveryRequiresFullArchive(session))
            throw LegacyBalanceNotCurrent(LegacyBalanceNotCurrent::RequiresFullArchive{});
        // Either typed v3 class (#939): a native wallet keeps the legacy
        // column Absent even once native-complete.
        state = lease->TypedTransparentState();
        if (state == dinero::WalletManager::LegacyTransparentState::Absent) {
            unenrolled_scan_height = lease->UnenrolledLegacyTransparentScanHeight();
            native_unservable = lease->HasOrchardOwnerState() && !lease->NativeV3Enrollable();
        }
    }
    if (state == dinero::WalletManager::LegacyTransparentState::Absent ||
        state == dinero::WalletManager::LegacyTransparentState::Pending) {
        // A full-archive v3 node enrolls an Absent/Pending wallet (legacy or
        // native) only with its seed. While the wallet is locked that
        // enrollment is deferred, so say so instead of "catching up" (#939).
        auto v3_source = ctx.daemon && ctx.daemon->chainstate
            ? std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate)
            : nullptr;
        if (v3_source && v3_source->HasFullArchiveWalletIndexV3() && native_unservable)
            throw LegacyBalanceNotCurrent(LegacyBalanceNotCurrent::NativeUnsupported{});
        if (v3_source && v3_source->HasFullArchiveWalletIndexV3() && wallet.isWalletLocked())
            throw LegacyBalanceNotCurrent(LegacyBalanceNotCurrent::UnlockRequired{});
        if (state == dinero::WalletManager::LegacyTransparentState::Pending)
            if (const auto refused = wallet.LegacyReconcileRefusalFor(session))
                throw LegacyBalanceNotCurrent(*refused);
    }
    if (state == dinero::WalletManager::LegacyTransparentState::Pending) {
        LegacyBalanceNotCurrent waiting;
        if (const auto reason = wallet.LegacyReconcileWaitFor(session)) waiting.wait_reason = *reason;
        throw waiting;
    }
    if (state == dinero::WalletManager::LegacyTransparentState::Absent) {
        // A v3 full-archive index begins with every v2 coin quarantined. An
        // unenrolled wallet has no owner-scoped index receipt, even when its
        // old SQL scan height happens to equal the selected tip.
        auto source = ctx.daemon && ctx.daemon->chainstate
            ? std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate)
            : nullptr;
        if (source && source->HasFullArchiveWalletIndexV3())
            throw LegacyBalanceNotCurrent();
        // An old full-node wallet may be opened at its H(activation-1) SQL
        // watermark while canonical replay is still waiting for an archival
        // body. A failed source capture happens before the pending marker can
        // be written. Refuse that old amount rather than calling it current.
        if (unenrolled_scan_height && !GetConfig().utreexo_stateless && source) {
            const auto activation = dinero::Params().orchard_activation_height;
            if (source && !source->IsAssumeUTXOActive() &&
                source->GetSnapshotWalletRecoveryBaseHeight() == 0 &&
                activation != UINT32_MAX && activation > 0 &&
                *unenrolled_scan_height < activation &&
                source->getBlockHeight() >= activation) {
                const auto selected = source->getUtreexoRpcSnapshot();
                if (!selected.ok() || selected->height >= activation &&
                    *unenrolled_scan_height < selected->height)
                    throw LegacyBalanceNotCurrent();
            }
        }
        return read(wallet, selected_name);
    }

#if DINERO_WALLET_RAW_ORCHARD
    auto source = ctx.daemon && ctx.daemon->chainstate
        ? std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate)
        : nullptr;
    if (!source) throw LegacyBalanceNotCurrent();
    const auto before = source->getUtreexoRpcSnapshot();
    if (!before.ok()) throw LegacyBalanceNotCurrent();
    std::unique_ptr<dinero::ChainstateService::WalletIndexUse> v3_index;
    if (source->HasFullArchiveWalletIndexV3()) {
        try {
            v3_index = dinero::ChainstateService::AcquireWalletIndexUse(source);
        } catch (...) {
            throw LegacyBalanceNotCurrent();
        }
    }

    using Result = decltype(read(wallet, selected_name));
    std::optional<Result> value;
    {
        // This outer lease prevents a wallet switch between receipt and the
        // protected operation. Never hold a wallet lock while capturing
        // selected-chain state.
        auto lease = wallet.AcquireDatabaseLease();
        if (lease->Session() != session || lease->WalletName() != selected_name ||
            lease->TypedTransparentState() != dinero::WalletManager::LegacyTransparentState::Complete)
            throw LegacyBalanceNotCurrent();
        try {
            lease->RequireLegacyTransparentFinancialReady();
        } catch (const dinero::WalletManager::HeightPublicationPending&) {
            // Delivery wrote this wallet's heights but has not published them
            // yet: the same retryable state as any other catch-up.
            throw LegacyBalanceNotCurrent();
        }
        const auto ordinary = dinero::ReadRuntimeOrdinaryWalletTip(wallet, session);
        if (!ordinary || ordinary->second != before->height ||
            ordinary->first != before->block_hash)
            throw LegacyBalanceNotCurrent();
        if (v3_index) {
            bool current = false;
            try {
                current = dinero::IsRuntimeV3MetadataIndex(v3_index->Index()) &&
                    dinero::RuntimeV3IndexWalletTipCurrent(v3_index->Index(), *lease,
                        before->block_hash, before->height);
            } catch (...) {
                throw LegacyBalanceNotCurrent();
            }
            if (!current) throw LegacyBalanceNotCurrent();
        }
        value.emplace(read(wallet, selected_name));
    }
    const auto after = source->getUtreexoRpcSnapshot();
    if (!after.ok() || after->height != before->height ||
        after->block_hash != before->block_hash)
        throw LegacyBalanceNotCurrent();
    return std::move(*value);
#else
    // A wallet that was migrated by an Orchard-enabled binary must remain
    // unavailable if this binary cannot verify its typed delivery receipt.
    throw LegacyBalanceNotCurrent();
#endif
}

// The coins of deposits into private accounts that wait. They are read once for
// a request: a payment takes other coins, and the balance shows them as locked.
static std::set<std::string> HeldByDeposits(dinero::WalletManager& wallet) {
#if DINERO_WALLET_RAW_ORCHARD
    return dinero::wallet::CoinsHeldByDeposits(wallet);
#else
    (void)wallet;
    return {};
#endif
}

// The coins that a new payment leaves alone: those of deposits and of payments
// that wait, and those locked by hand. Read once for a request, not for every
// coin: the waiting payments are unsealed and checked for it.
static std::set<std::string> ReservedCoins(dinero::WalletManager& wallet) {
    auto coins = HeldByDeposits(wallet);
    for (auto& coin : wallet.getLockedUTXOs()) coins.insert(std::move(coin));
    return coins;
}

static dinero::WalletManager::BalanceSummary ReadCurrentWalletBalanceSummary(
    const ExecutionContext& ctx, const std::shared_ptr<dinero::WalletService>& service) {
    return ReadWithCurrentLegacyTransparentTip(ctx, service,
        [](dinero::WalletManager& wallet, const std::string& name) {
            return wallet.getBalanceSummary(name, HeldByDeposits(wallet));
        });
}

static void MarkLegacyBalanceNotCurrent(din::Json& result,
                                        const LegacyBalanceNotCurrent& error) {
    result["error"] = error.what();
    result["error_code"] = error.upgrade_required ? "wallet_index_upgrade_required"
                         : error.requires_full_archive ? "wallet_requires_full_archive"
                         : error.unlock_required ? "wallet_unlock_required"
                         : error.native_unsupported ? "wallet_native_unsupported_on_v3"
                         : error.history_unprovable ? "wallet_history_unprovable"
                         : error.unconfirmed_sends ? "wallet_unconfirmed_sends"
                                                    : "wallet_balance_not_current";
    result["retryable"] = !error.upgrade_required && !error.requires_full_archive &&
                          !error.unlock_required && !error.native_unsupported &&
                          !error.history_unprovable && !error.unconfirmed_sends;
    if (!error.wait_reason.empty()) result["wait_reason"] = error.wait_reason;
}

bool RefuseIfLegacyTransparentTipNotCurrent(
    const ExecutionContext& ctx, const std::shared_ptr<dinero::WalletService>& service,
    din::Json& result) {
    try {
        (void)ReadWithCurrentLegacyTransparentTip(ctx, service,
            [](dinero::WalletManager&, const std::string&) { return true; });
        return false;
    } catch (const LegacyBalanceNotCurrent& error) {
        MarkLegacyBalanceNotCurrent(result, error);
        return true;
    }
}

static bool RefuseAfterLegacyTransparentRead(
    const ExecutionContext& ctx, const std::shared_ptr<dinero::WalletService>& service,
    din::Json& result) {
    din::Json refusal;
    if (!RefuseIfLegacyTransparentTipNotCurrent(ctx, service, refusal)) return false;
    // The caller may already have populated amounts. Replace the whole payload
    // so a late selected-tip change cannot leak stale numbers with an error.
    if (result.isObject() && result.isMember("walletname"))
        refusal["walletname"] = result["walletname"];
    result = std::move(refusal);
    return true;
}

static dinero::WalletManager::LegacyTransparentState ReadLegacyTransparentScope(
    const std::shared_ptr<dinero::WalletService>& service,
    const std::string& expected_name) {
    auto use = dinero::WalletService::AcquireWalletUse(service);
    auto lease = use->Wallet().AcquireDatabaseLease();
    if (lease->WalletName() != expected_name) throw LegacyBalanceNotCurrent();
    const auto state = lease->LegacyTransparentState();
    if (state == dinero::WalletManager::LegacyTransparentState::Pending)
        throw LegacyBalanceNotCurrent();
    return state;
}

// #939: send capability of a native v3 wallet. nullopt: not a native v3
// wallet. true: native-complete and the recovered-v3 payment source is ready.
static std::optional<bool> NativeV3SendState(const ExecutionContext& ctx,
                                             const std::shared_ptr<dinero::WalletService>& service,
                                             const std::string& expected_name) {
    const auto source = ctx.daemon && ctx.daemon->chainstate
        ? std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate)
        : nullptr;
    if (!source || !source->HasFullArchiveWalletIndexV3()) return std::nullopt;
    {
        auto use = dinero::WalletService::AcquireWalletUse(service);
        auto lease = use->Wallet().AcquireDatabaseLease();
        if (lease->WalletName() != expected_name) return std::nullopt;
        const auto native = lease->NativeV3TransparentState();
        if (native == dinero::WalletManager::NativeV3State::Absent) return std::nullopt;
        if (native != dinero::WalletManager::NativeV3State::Complete) return false;
    }
    // Selected-source readiness takes the selected lock: no wallet lease held.
    if (!source->RecoveredV3TransparentSendSourceReady()) return false;
#if DINERO_WALLET_RAW_ORCHARD
    return rpc_context_native_v3_ordinary_inventory_ready(ctx, expected_name);
#else
    return true;
#endif
}

// #939 phase 2: the selected wallet is a native v3 wallet (enrollment begun)
// on a full-archive v3 node, so its receive addresses come from the pool.
static bool NativeV3PoolWallet(const ExecutionContext& ctx,
                               const std::shared_ptr<dinero::WalletService>& service) {
    const auto source = ctx.daemon && ctx.daemon->chainstate
        ? std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate)
        : nullptr;
    if (!source || !source->HasFullArchiveWalletIndexV3()) return false;
    auto use = dinero::WalletService::AcquireWalletUse(service);
    auto lease = use->Wallet().AcquireDatabaseLease();
    if (lease->WalletName().empty() ||
        (!ctx.walletName.empty() && lease->WalletName() != ctx.walletName)) return false;
    return lease->LegacyTransparentState() == dinero::WalletManager::LegacyTransparentState::Absent &&
        lease->NativeV3TransparentState() != dinero::WalletManager::NativeV3State::Absent;
}

// #939 phase 2: wallet.getnewaddress for a native v3 wallet. Taproot and
// (v8.2.4) P2MR come from their sealed pools (writes only the unguarded pool
// row). Nothing here derives a script.
static din::Json NativeV3PoolGetNewAddress(const ExecutionContext& ctx,
                                           const std::shared_ptr<dinero::WalletService>& service,
                                           const din::Json& params) {
    din::Json result;
    std::string normalized, label;
    if (!params.empty() && params[0].is<std::string>())
        for (char c : params[0].as<std::string>())
            normalized += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (params.size() >= 2 && params[1].is<std::string>()) label = params[1].as<std::string>();
    // A "p2mr" receive default asks for P2MR; "split" degrades to Taproot.
    if (normalized.empty() && service->get().getSetting("receive_default", "") == "p2mr")
        normalized = "p2mr";
    if (normalized == "p2mr" || normalized == "p2mr_v3") {
        // v8.2.4: P2MR comes from the sealed P2MR pool (unguarded row only).
        auto use = dinero::WalletService::AcquireWalletUse(service);
        const auto issued = use->Wallet().issueNativeP2MRPoolAddress(label);
        if (issued.address.empty()) {
            result["error"] = issued.error;
            result["error_code"] = issued.error_code;
            result["retryable"] = issued.retryable;
            return result;
        }
        result["address"] = issued.address;
        result["address_type"] = "p2mr";
        result["rpc_schema"] = "din.wallet.v1";
        return result;
    }
    if (!normalized.empty() && normalized != "taproot" && normalized != "p2tr" &&
        normalized != "bech32m" && normalized != "witness_v1_taproot") {
        result["error"] = "Unsupported address_type. Use 'taproot', 'p2tr', or 'p2mr'";
        return result;
    }
    auto use = dinero::WalletService::AcquireWalletUse(service);
    const auto issued = use->Wallet().issueNativePoolAddress(label);
    if (issued.address.empty()) {
        result["error"] = issued.error;
        result["error_code"] = issued.error_code;
        result["retryable"] = issued.retryable;
        return result;
    }
    result["address"] = issued.address;
    result["address_type"] = "taproot";
    result["rpc_schema"] = "din.wallet.v1";
    if (ctx.logger)
        ctx.logger->info("[wallet.getnewaddress] Issued pooled taproot address: " + issued.address);
    return result;
}

static void MarkNativeV3SendReady(din::Json& result) {
    result["send_ready"] = true;
    result["send_scope"] = "transparent_native_v3";
    result.removeMember("send_unavailable_reason");
    result.removeMember("send_unavailable_code");
}

static void MarkNativeV3SendUnavailable(din::Json& result,bool locked) {
    result["send_ready"] = false;
    if (locked) {
        result["send_unavailable_reason"] = "Unlock this wallet to authenticate its Orchard ownership inventory";
        result["send_unavailable_code"] = "wallet_locked";
        return;
    }
    result["send_unavailable_reason"] = dinero::WalletManager::kNativeWalletSendUnavailableOnV3;
    result["send_unavailable_code"] = "wallet_native_send_unavailable_on_v3";
}

static void MarkLegacyTransparentLimitedScope(din::Json& result) {
    result["wallet_scope"] = "legacy_transparent_only";
    result["balance_scope"] = "transparent_current_tip";
    result["whole_wallet_ready"] = false;
    result["send_ready"] = false;
    result["send_unavailable_reason"] = "Orchard wallet enrollment is required before sending";
}

static bool RefuseLegacyTransparentWalletOwnership(din::Json& result,
                                                   const char* error) {
    // These helpers are JSON preflights. A failed lease must stop the caller
    // before it reaches signing or address mutation, without escaping past an
    // RPC adapter that normally returns an error object.
    result = din::Json(Json::objectValue);
    result["error"] = error;
    return true;
}

bool RefuseIfLegacyTransparentSpendUnavailable(
    const ExecutionContext& ctx, const std::shared_ptr<dinero::WalletService>& service,
    din::Json& result) {
    try {
        // Preserve the adapter's selected-wallet error before the freshness
        // probe, which also checks the name but reports only a generic read
        // ownership failure. Release this lease before reading chain state.
        if (!ctx.walletName.empty()) {
            auto selected_use = dinero::WalletService::AcquireWalletUse(service);
            auto selected_lease = selected_use->Wallet().AcquireDatabaseLease();
            if (selected_lease->WalletName() != ctx.walletName)
                return RefuseLegacyTransparentWalletOwnership(result, "wallet_selection_changed");
        }
        if (RefuseIfLegacyTransparentTipNotCurrent(ctx, service, result)) return true;
        auto use = dinero::WalletService::AcquireWalletUse(service);
        auto lease = use->Wallet().AcquireDatabaseLease();
        if (lease->WalletName().empty() ||
            (!ctx.walletName.empty() && lease->WalletName() != ctx.walletName))
            return RefuseLegacyTransparentWalletOwnership(result, "wallet_selection_changed");
        if (lease->NativeV3TransparentState() != dinero::WalletManager::NativeV3State::Absent) {
            // #939 phase 1: a native v3 wallet has no send route yet. The
            // ordinary payment path would derive change (a guarded write)
            // and its source binding is the v2 index; refuse honestly.
            const auto source = ctx.daemon && ctx.daemon->chainstate
                ? std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate)
                : nullptr;
            if (source && source->HasFullArchiveWalletIndexV3()) {
                result["error"] = dinero::WalletManager::kNativeWalletSendUnavailableOnV3;
                result["error_code"] = "wallet_native_send_unavailable_on_v3";
                result["retryable"] = false;
                return true;
            }
        }
        if (lease->LegacyTransparentState() !=
            dinero::WalletManager::LegacyTransparentState::Complete) return false;
        // Address/change derivation changes the ordinary script domain and
        // invalidates the receipt. This class has no Orchard catalog from which
        // the postactivation payment path can re-establish that authority.
        result["error"] = "Transparent-only recovered wallet cannot sign or send without Orchard wallet enrollment";
        result["error_code"] = "wallet_transparent_only_send_unavailable";
        MarkLegacyTransparentLimitedScope(result);
        return true;
    } catch (const std::exception&) {
        return RefuseLegacyTransparentWalletOwnership(result, "wallet_ownership_unavailable");
    }
}

// Before a public payment picks coins and takes a change address: give the
// private accounts of the wallet a moment to read the newest block, because the
// payment is refused without that. Holds no lock and no database meanwhile.
static bool RefuseWhilePrivateAccountsAreBehind(
    dinero::WalletManager& wallet, const dinero::ChainstateService& source,
    std::chrono::milliseconds limit, din::Json& result) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!source.PrivateAccountsHaveReadTip(wallet)) {
        if (std::chrono::steady_clock::now() >= until) {
            result["error"] = "The wallet is still reading the newest block. Nothing was sent. Try again in a few seconds.";
            result["error_code"] = "wallet_balance_not_current";
            result["retryable"] = true;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}
constexpr std::chrono::milliseconds kPrivateAccountsWait{10000};

bool RefuseIfLegacyTransparentAddressMutation(
    const ExecutionContext& ctx, const std::shared_ptr<dinero::WalletService>& service,
    din::Json& result) {
    try {
        auto use = dinero::WalletService::AcquireWalletUse(service);
        auto lease = use->Wallet().AcquireDatabaseLease();
        if (lease->WalletName().empty() ||
            (!ctx.walletName.empty() && lease->WalletName() != ctx.walletName))
            return RefuseLegacyTransparentWalletOwnership(result, "wallet_selection_changed");
        if (lease->LegacyTransparentState() ==
            dinero::WalletManager::LegacyTransparentState::Absent) {
            const auto source = ctx.daemon && ctx.daemon->chainstate
                ? std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate)
                : nullptr;
            if (source && source->HasFullArchiveWalletIndexV3() && lease->HasOrchardOwnerState()) {
                // #939: once native enrollment has begun, the script domain
                // is frozen (Pending: the reconcile proves exactly that
                // domain; Complete: a new row would invalidate both receipts
                // and receive funds no replay has covered). Before enrollment
                // the domain is still free; the route will cover it.
                if (lease->NativeV3TransparentState() != dinero::WalletManager::NativeV3State::Absent) {
                    result["error"] = dinero::WalletManager::kNativeWalletAddressUnavailableOnV3;
                    result["error_code"] = "wallet_native_address_unavailable_on_v3";
                    result["retryable"] = false;
                    return true;
                }
                // A wallet the route can never enroll would receive funds
                // this node cannot show: keep the interim refusal.
                if (!lease->NativeV3Enrollable()) {
                    result["error"] = dinero::WalletManager::kNativeWalletUnsupportedOnV3;
                    result["error_code"] = "wallet_native_unsupported_on_v3";
                    result["retryable"] = false;
                    return true;
                }
            }
            return false;
        }
        result["error"] = "Recovered transparent-only wallet cannot issue new addresses during migration";
        result["error_code"] = "wallet_transparent_only_address_unavailable";
        return true;
    } catch (const std::exception&) {
        return RefuseLegacyTransparentWalletOwnership(result, "wallet_ownership_unavailable");
    }
}

// Advisory only. Never add this to stored unconfirmed rows, totals, coin
// selection or send readiness. A missing or incomplete capture stays null.
static void AddPendingPublicEffect(const ExecutionContext& ctx,
                                   const std::shared_ptr<dinero::WalletService>& service,
                                   const std::string& name, uint64_t session, din::Json& result) {
    if (!ctx.daemon->mempool) return;
    try {
        // Chain/mempool guards and wallet database leases must not overlap.
        const auto pending = [&] {
            auto use = dinero::MempoolService::AcquirePoolUse(ctx.daemon->mempool);
            return use->Pool().CaptureEntriesWithInputCoins();
        }();
        const auto scripts = [&] {
            auto use = dinero::WalletService::AcquireWalletUse(service);
            auto lease = use->Wallet().AcquireDatabaseLease();
            if (lease->Session() != session || lease->WalletName() != name)
                throw LegacyBalanceNotCurrent();
            return pending.empty() ? std::set<std::string>{} : lease->PublicScriptHexes();
        }();
        int64_t net = 0;
        uint64_t count = 0;
        for (const auto& entry : pending) {
            const auto effect = din::pendingEffectWhere(entry, [&](const auto& script) {
                return scripts.count(util::hex(script)) != 0;
            });
            if (effect.input || effect.output) ++count;
            const auto magnitude = effect.net < 0 ? uint64_t{0} - uint64_t(effect.net) : uint64_t(effect.net);
            din::addPendingAmount(net, magnitude, effect.net < 0);
        }
        result["pending_public_delta_una"] = Json::Int64(net);
        result["pending_public_count"] = Json::UInt64(count);
    } catch (const LegacyBalanceNotCurrent&) {
        throw;
    } catch (const std::exception&) {
        // The confirmed balance remains useful even if an input is unavailable.
    }
}

din::Json rpc_context_wallet_getbalance(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    if (!wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }
    try {
        result["walletname"] = wallet_service->getCurrentWalletName();
        const bool include_pending = params.isObject() && params["include_pending_public"].isBool() &&
                                     params["include_pending_public"].asBool();
        if (include_pending) {
            result["pending_public_delta_una"] = din::Json();
            result["pending_public_count"] = din::Json();
        }
        if (const auto refusal = ImportedRuntimeBalanceRefusal(ctx)) {
            auto unavailable = *refusal;
            unavailable["walletname"] = result["walletname"];
            auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
            auto index_use=dinero::ChainstateService::AcquireWalletIndexUse(source);
            auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet_service);
            uint64_t session;std::string intended;
            {auto lease=wallet_use->Wallet().AcquireDatabaseLease();
             if(!ctx.walletName.empty()&&ctx.walletName!=lease->WalletName())return unavailable;
             intended=lease->WalletName();session=lease->Session();}
            const auto captured=source->readImportedRuntimeWalletBalance(wallet_use->Wallet(),index_use->Index(),session,intended);
            if(!captured.ok())return unavailable;
            // Entire numeric payload uses this immutable owned capture. Do not
            // fall through to independent confidential/asset/legacy row reads.
            const auto& summary=(*captured)->Summary();const auto& balance=summary.balance;
            result["reservation_status"]=ReservationStatusName(summary.reservations);
            result["confirmed"]=balance.confirmed;result["unconfirmed"]=balance.unconfirmed;
            result["immature"]=balance.immature;result["total"]=balance.total;
            result["locked"]=ReservationAmount(summary.locked);
            result["spendable"]=ReservationAmount(summary.available_confirmed);result["utxo_count"]=balance.utxo_count;
            result["pq_balance_una"]=Json::UInt64(summary.pq_confirmed_una);
            result["pq_balance_din"]=double(summary.pq_confirmed_una)/1e8;
            result["pq_ratio"]=balance.confirmed>0?(double(summary.pq_confirmed_una)/1e8)/balance.confirmed:0.0;
            result["breakdown"]["spendable"]=ReservationAmount(summary.available_confirmed);
            result["breakdown"]["pending"]=balance.unconfirmed;
            result["breakdown"]["unspendable"]=ReservationAmount(summary.unavailable_confirmed_and_immature);
            result["walletname"]=summary.wallet_name;
            result["balance_scope"]="current_tip_ordinary";result["whole_wallet_ready"]=false;
            result["checkpoint_height"]=Json::UInt64((*captured)->TipHeight());
            result["checkpoint_hash"]=(*captured)->TipHash().GetHex();
            result["applied_sequence"]=Json::UInt64((*captured)->Cursor().sequence);
            result["rpc_schema"]="din.wallet.v1";return result;
        }
        auto& mgr = wallet_service->get();

        // Sync gate: wait for wallet worker to catch up to chain tip.
        if (ctx.daemon->chainstate) {
            auto cs = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
            if (cs) {
                // A completed transparent-only wallet uses the exact receipt
                // and selected-tip fence below, with an immediate retryable
                // refusal while behind. Keep the legacy wait for other wallets.
                auto lease = mgr.AcquireDatabaseLease();
                const bool marked = lease->TypedTransparentState() !=
                    dinero::WalletManager::LegacyTransparentState::Absent;
                lease.reset();
                if (!marked) mgr.WaitForHeight(cs->getBlockHeight(), std::chrono::milliseconds(5000));
            }
        }

        const auto pending_session = include_pending ? mgr.AcquireDatabaseLease()->Session() : 0;
        const auto summary = ReadCurrentWalletBalanceSummary(ctx, wallet_service);
        const auto& balance = summary.balance;
        const bool transparent_only = ReadLegacyTransparentScope(wallet_service, summary.wallet_name) ==
            dinero::WalletManager::LegacyTransparentState::Complete;
        auto v3_source = ctx.daemon->chainstate
            ? std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate)
            : nullptr;
        const bool transparent_send = transparent_only && v3_source &&
            v3_source->RecoveredV3TransparentSendSourceReady();
        const auto native_send_state = NativeV3SendState(ctx, wallet_service, summary.wallet_name);
        const bool native_no_send = native_send_state && !*native_send_state;
        const bool native_send = native_send_state && *native_send_state;
        result["walletname"] = summary.wallet_name;
        if (transparent_only) MarkLegacyTransparentLimitedScope(result);
        if (transparent_send) {
            result["send_ready"] = true;
            result["send_scope"] = "transparent_recovered_v3";
            result.removeMember("send_unavailable_reason");
        }
        if (native_no_send) MarkNativeV3SendUnavailable(result,wallet_service->get().isWalletLocked());
        if (native_send) MarkNativeV3SendReady(result);
        result["reservation_status"] = ReservationStatusName(summary.reservations);

        // Phase 35: Enhanced balance breakdown
        result["confirmed"] = balance.confirmed;
        result["unconfirmed"] = balance.unconfirmed;
        result["immature"] = balance.immature;
        result["locked"] = ReservationAmount(summary.locked);
        result["total"] = balance.total;
        result["spendable"] = (transparent_only && !transparent_send) || native_no_send
            ? din::Json(Json::nullValue) : ReservationAmount(summary.available_confirmed);
        result["utxo_count"] = balance.utxo_count;
        if (mgr.PublicCoinsNeedFullHistory(mgr.AcquireDatabaseLease()->Session())) {
            result["public_coins_incomplete"] = true;
            result["warning"] = dinero::WalletManager::kPublicCoinsNeedFullHistory;
        }

        // Same wallet snapshot as the balance and recorded reservations.
        result["pq_ratio"] = balance.confirmed > 0
            ? (static_cast<double>(summary.pq_confirmed_una) / 1e8) / balance.confirmed : 0.0;
        result["pq_balance_din"] = static_cast<double>(summary.pq_confirmed_una) / 1e8;
        result["pq_balance_una"] = static_cast<Json::UInt64>(summary.pq_confirmed_una);

        // Phase 35: Detailed breakdown for verification
        din::Json breakdown;
        breakdown["spendable"] = transparent_only && !transparent_send
            ? din::Json(Json::nullValue) : ReservationAmount(summary.available_confirmed);
        breakdown["pending"] = balance.unconfirmed;  // unconfirmed
        breakdown["unspendable"] = ReservationAmount(summary.unavailable_confirmed_and_immature);
        result["breakdown"] = breakdown;

        // Phase F: Add confidential balance if chainstate/UTXOIndex available
        if (!transparent_only && ctx.daemon->chainstate) {
            auto chainstate = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
            if (chainstate && chainstate->utxoIndex()) {
                try {
                    int64_t conf_balance_una = chainstate->utxoIndex()->GetConfidentialBalance().GetInt64();  // Phase M.6.2
                    double conf_balance_din = static_cast<double>(conf_balance_una) / 1e8;
                    int64_t total_with_conf_una = static_cast<int64_t>(balance.total * 1e8) + conf_balance_una;
                    double total_with_conf = static_cast<double>(total_with_conf_una) / 1e8;

                    result["confidential"] = conf_balance_din;
                    result["total_with_confidential"] = total_with_conf;
                } catch (const std::exception& e) {
                    // Silently skip confidential balance if error occurs
                    // Transparent balance still works
                }
            }
        }
        if (transparent_only) {
            result["confidential"] = din::Json(Json::nullValue);
            result["total_with_confidential"] = din::Json(Json::nullValue);
        }

        // Phase 33.6: The global asset registry has no v3 wallet receipt.
        // Keep the transparent-only response limited to authenticated DIN.
        if (!transparent_only) {
        try {
            auto& asset_registry = dinero::assets::GetAssetRegistry();
            auto addresses = wallet_service->get().getWalletAddresses();

            // Aggregate asset balances across all wallet addresses
            std::map<std::string, uint64_t> asset_totals;  // asset_id_hex -> total balance

            for (const auto& addr : addresses) {
                auto asset_balances = asset_registry.getAddressBalances(addr);
                for (const auto& ab : asset_balances) {
                    std::string asset_id_hex = dinero::assets::AssetIDToHex(ab.asset_id);
                    asset_totals[asset_id_hex] += ab.confirmed_balance;
                }
            }

            // Add assets to result
            if (!asset_totals.empty()) {
                din::Json assets_obj;
                for (const auto& [asset_id, amount] : asset_totals) {
                    // Get asset metadata for display
                    auto id_opt = dinero::assets::AssetIDFromHex(asset_id);
                    if (!id_opt.has_value()) continue;
                    auto summary = asset_registry.getAssetSummary(*id_opt);

                    din::Json asset_entry;
                    asset_entry["balance"] = static_cast<double>(amount);
                    if (summary.has_value()) {
                        asset_entry["name"] = summary->metadata.name;
                        asset_entry["ticker"] = summary->metadata.ticker;
                        asset_entry["decimals"] = static_cast<int>(summary->metadata.decimals);
                        // Format balance with decimals
                        double formatted = static_cast<double>(amount) /
                            std::pow(10, summary->metadata.decimals);
                        asset_entry["formatted"] = formatted;
                    }
                    assets_obj[asset_id] = asset_entry;
                }
                result["assets"] = assets_obj;
                result["asset_count"] = static_cast<int>(asset_totals.size());
            }
        } catch (const std::exception& e) {
            // Asset registry may not be initialized - silently skip
            // DIN balance still works
        }
        }

        if (include_pending) {
            AddPendingPublicEffect(ctx, wallet_service, summary.wallet_name, pending_session, result);
            if (mgr.AcquireDatabaseLease()->Session() != pending_session)
                throw LegacyBalanceNotCurrent();
        }
        if (RefuseAfterLegacyTransparentRead(ctx, wallet_service, result)) return result;
        result["rpc_schema"] = "din.wallet.v1";
    } catch (const LegacyBalanceNotCurrent& e) {
        // A late owner change must discard every already-populated amount.
        const auto owner = result["walletname"];
        result = din::Json();
        result["walletname"] = owner;
        MarkLegacyBalanceNotCurrent(result, e);
    } catch (const std::exception& e) {
        result["error"] = std::string("Balance query error: ") + e.what();
    }

    return result;
}

/**
 * wallet.getwalletinfo - Get wallet status information
 *
 * Phase 35.1: Wallet Introspection & UX
 *
 * Returns comprehensive wallet state aggregation:
 * - Wallet name
 * - Balance breakdown (confirmed, unconfirmed, immature, locked)
 * - Transaction count
 * - Address count
 * - HD wallet status
 *
 * Read-only operation - no behavioral changes.
 */
// The open wallet's lasting restore status (wallet/restore_recovery.h), or
// null when it has none. Reads no balance, so it answers in every state.
static din::Json RestoreRecoveryJson(dinero::WalletManager& mgr) {
    const auto restored = dinero::wallet::DecodeRestoreRecovery(
        mgr.getSetting(dinero::wallet::kRestoreRecoverySetting));
    if (!restored) return din::Json();
    bool v3_complete = false;
    if (restored->route == "native_v3") {
        try {
            auto lease = mgr.AcquireDatabaseLease();
            // Coins can be on addresses that the wallet has yet to look for.
            v3_complete = lease->TypedTransparentState() ==
                              dinero::WalletManager::LegacyTransparentState::Complete &&
                          !lease->NativeV3PoolNeedsExtension();
        } catch (const std::exception& e) {
            // Unknown is reported as not yet complete, never as an error.
            dinero::g_logger.warning(std::string("Restore status: v3 state unavailable: ") + e.what());
        }
    }
    const bool p2mr_unavailable = mgr.getSetting(dinero::WalletManager::kRecoveredPqMasterSetting).empty();
    const auto view = dinero::wallet::ViewRestoreRecovery(
        *restored, RestoreRunning(mgr.current()), v3_complete, mgr.isWalletLocked(), p2mr_unavailable);
    din::Json recovery = din::obj();
    recovery["route"] = restored->route;
    recovery["state"] = view.state;
    if (!view.detail.empty()) recovery["detail"] = view.detail;
    if (p2mr_unavailable) recovery["p2mr_unavailable"] = true;
    return recovery;
}

din::Json rpc_context_wallet_getwalletinfo(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    if (!wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        auto& mgr = wallet_service->get();

        // Wallet name
        result["walletname"] = mgr.current();
        // v8.2.4 (#939): Orchard account 0 of a restored wallet is recovered
        // in the background; say so, and why it is not progressing if not.
        if (mgr.getSetting(dinero::WalletManager::kOrchardAccount0RestorePendingSetting) == "1") {
            din::Json recovery = din::obj();
            const auto status = mgr.getSetting(dinero::WalletManager::kOrchardAccount0RestoreStatusSetting);
            recovery["state"] = mgr.isWalletLocked() ? "waiting_for_unlock" : "in_progress";
            if (!status.empty()) recovery["detail"] = status;
            result["orchard_account0_recovery"] = recovery;
        }
        // The lasting status of a restore from the phrase: whether its
        // history and P2MR addresses have been found (restore_recovery.h).
        if (auto recovery = RestoreRecoveryJson(mgr); !recovery.isNull())
            result["restore_recovery"] = recovery;

        // Keep non-secret loaded-wallet metadata available without reporting
        // ordinary rows as a current mixed balance. This branch writes no
        // baseline/schema/identity, and still checks the requested wallet.
        // Shown once by the app: a recovery set rows aside (file names only).
        // Display only: any failure to read it omits the field and never
        // fails wallet info.
        try {
            auto lease = mgr.AcquireDatabaseLease();
            if (!lease->WalletName().empty() &&
                (ctx.walletName.empty() || lease->WalletName() == ctx.walletName))
                if (const auto notice = lease->RecoverySetAsideNotice()) {
                    din::Json parsed;
                    Json::CharReaderBuilder reader;std::string errors;
                    std::istringstream in(*notice);
                    if (Json::parseFromStream(reader, in, &parsed, &errors) && parsed.isObject())
                        result["recovery_set_aside"] = parsed;
                }
        } catch (const std::exception&) {
            result.removeMember("recovery_set_aside");
        }
        if (const auto refusal = ImportedRuntimeBalanceRefusal(ctx)) {
            auto lease = mgr.AcquireDatabaseLease();
            if (lease->WalletName().empty() ||
                (!ctx.walletName.empty() && lease->WalletName() != ctx.walletName))
                throw std::runtime_error("Wallet info selection changed");
            result["walletname"] = lease->WalletName();
            result["balance_status"] = "reconciliation_required";
            result["balance_error"] = (*refusal)["error"];
            result["error_code"] = (*refusal)["error_code"];
            result["retryable"] = true;
        } else {
        // Balance aggregation (read-only), original non-imported behavior.
        const auto summary = ReadCurrentWalletBalanceSummary(ctx, wallet_service);
        const auto& balance = summary.balance;
        const bool transparent_only = ReadLegacyTransparentScope(wallet_service, summary.wallet_name) ==
            dinero::WalletManager::LegacyTransparentState::Complete;
        auto v3_source = ctx.daemon->chainstate
            ? std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate)
            : nullptr;
        const bool transparent_send = transparent_only && v3_source &&
            v3_source->RecoveredV3TransparentSendSourceReady();
        const auto native_send_state = NativeV3SendState(ctx, wallet_service, summary.wallet_name);
        const bool native_no_send = native_send_state && !*native_send_state;
        const bool native_send = native_send_state && *native_send_state;
        result["walletname"] = summary.wallet_name;
        if (transparent_only) MarkLegacyTransparentLimitedScope(result);
        if (transparent_send) {
            result["send_ready"] = true;
            result["send_scope"] = "transparent_recovered_v3";
            result.removeMember("send_unavailable_reason");
        }
        if (native_no_send) MarkNativeV3SendUnavailable(result,wallet_service->get().isWalletLocked());
        if (native_send) MarkNativeV3SendReady(result);
        result["reservation_status"] = ReservationStatusName(summary.reservations);
        result["balance"] = balance.total;
        result["transparent_balance"] = balance.total;
        result["confirmed_balance"] = balance.confirmed;
        result["unconfirmed_balance"] = balance.unconfirmed;
        result["immature_balance"] = balance.immature;
        result["confidential_balance"] = transparent_only ? din::Json(Json::nullValue) : din::Json(0.0);
        result["total_with_confidential"] = transparent_only ? din::Json(Json::nullValue) : din::Json(balance.total);

        if (!transparent_only && ctx.daemon->chainstate) {
            auto chainstate = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
            if (chainstate && chainstate->utxoIndex()) {
                try {
                    const int64_t conf_balance_una = chainstate->utxoIndex()->GetConfidentialBalance().GetInt64();
                    const double conf_balance_din = static_cast<double>(conf_balance_una) / 1e8;
                    result["confidential_balance"] = conf_balance_din;
                    result["total_with_confidential"] = balance.total + conf_balance_din;
                } catch (const std::exception&) {
                    // Keep wallet info available even if the confidential index is unavailable.
                }
            }
        }

        // Locked balance (Phase 35.3)
        result["locked_balance"] = ReservationAmount(summary.locked);

        // Spendable balance
        result["spendable_balance"] = transparent_only && !transparent_send
            ? din::Json(Json::nullValue) : ReservationAmount(summary.available_confirmed);
        result["utxo_count"] = balance.utxo_count;
        result["immature_utxo_count"] = balance.immature_utxo_count;
        }

        // Transaction count (read-only - no limit to get full count)
        auto tx_history = mgr.getTransactionHistory(999999, 0);
        result["txcount"] = static_cast<int>(tx_history.size());

        // Address count (read-only)
        auto addresses = mgr.listAddresses(false);  // Don't need labels for count
        result["address_count"] = static_cast<int>(addresses.size());

        // HD wallet status (read-only check)
        result["hd_enabled"] = (mgr.getHDWallet() != nullptr);

        // Primary transparent address: first from address list
        try {
            auto addrs = mgr.listAddresses(false);
            if (!addrs.empty()) {
                result["primary_address"] = addrs[0].address;
            }
        } catch (const std::exception& e) {
            dinero::g_logger.warning("[wallet.getinfo] listAddresses failed: " + std::string(e.what()));
        }

        // Wallet encryption status (read-only)
        result["encrypted"] = mgr.isWalletEncrypted();
        result["locked"] = mgr.isWalletLocked();
        result["unlocked"] = !mgr.isWalletLocked();

        // Recovery status is intentionally non-secret so GUI/DineroDPI can
        // warn before a legacy raw-seed wallet receives more funds.
        const bool mnemonic_backed = mgr.hasAuthoritativeBip39Mnemonic();
        const bool backup_acknowledged =
            mnemonic_backed && mgr.getSetting("bip39_backup_acknowledged") == "1";
        result["mnemonic_backup_available"] = mnemonic_backed;
        result["backup_acknowledged"] = backup_acknowledged;
        result["backup_required"] = !backup_acknowledged;
        result["recovery_status"] = !mnemonic_backed
            ? "legacy_raw_seed"
            : (backup_acknowledged ? "mnemonic_acknowledged" : "mnemonic_backup_required");
        if (!mnemonic_backed) {
            result["recovery_warning"] =
                "No authoritative mnemonic exists for this wallet. Stop the daemon and preserve "
                "the active wallet database as the exact identity backup, then migrate funds to "
                "a mnemonic-backed wallet.";
        }

        // Scanning status (future: rescan progress tracking)
        result["scanning"] = false;

        // Wallet version/schema marker
        result["walletversion"] = 120000;  // Phase 1.1: Wallet introspection

        // Virtual keypool: HD wallet derives keys on demand
        result["keypoolsize"] = 1000;

        if (RefuseAfterLegacyTransparentRead(ctx, wallet_service, result)) return result;

    } catch (const LegacyBalanceNotCurrent& e) {
        result["balance_status"] = e.requires_full_archive ? "requires_full_archive"
                                 : e.unlock_required ? "unlock_required"
                                 : e.native_unsupported ? "native_unsupported_on_v3"
                                 : e.history_unprovable ? "history_unprovable"
                                 : e.unconfirmed_sends ? "unconfirmed_sends"
                                                        : "reconciliation_required";
        MarkLegacyBalanceNotCurrent(result, e);
    } catch (const std::exception& e) {
        result["error"] = std::string("Wallet info query error: ") + e.what();
    }

    return result;
}

/**
 * wallet.snapshot - Get a stable wallet state snapshot for light clients
 *
 * Returns a single read-only snapshot that aggregates:
 * - wallet identity and lock/encryption state
 * - sync progress
 * - balance breakdown
 * - current receive address and funded addresses
 * - recent typed history
 * - proof context (tip hash + current Utreexo commitment)
 *
 * Parameters (optional object or array):
 *   {
 *     "history_count": 20,
 *     "funded_address_limit": 20
 *   }
 * history_count is capped at 50 because address-scoped snapshots delegate to
 * blockchain.getaddressbatch; the legacy single-address history RPC permits 200.
 */
din::Json rpc_context_wallet_snapshot(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;
    result["rpc_schema"] = "din.wallet.snapshot.v1";

    int history_count = 20;
    int funded_address_limit = 20;
    if (params.isObject()) {
        if (params.isMember("history_count") && params["history_count"].isInt()) {
            history_count = params["history_count"].asInt();
        }
        if (params.isMember("funded_address_limit") && params["funded_address_limit"].isInt()) {
            funded_address_limit = params["funded_address_limit"].asInt();
        }
    } else if (params.isArray()) {
        if (params.size() >= 1 && params[0].isInt()) {
            history_count = params[0].asInt();
        }
        if (params.size() >= 2 && params[1].isInt()) {
            funded_address_limit = params[1].asInt();
        }
    }

    history_count = std::max(1, std::min(history_count, 50));
    funded_address_limit = std::max(1, std::min(funded_address_limit, 200));
    const auto scoped_addresses = ParseScopedSnapshotAddresses(params);

    din::Json wallet_obj;
    wallet_obj["loaded"] = false;
    wallet_obj["name"] = "";
    wallet_obj["encrypted"] = false;
    wallet_obj["locked"] = false;
    wallet_obj["unlocked"] = false;
    wallet_obj["hd_enabled"] = false;
    wallet_obj["scope"] = scoped_addresses.empty() ? "wallet" : "address_index";

    din::Json sync_obj;
    try {
        const auto sync_status = dinero::BuildWalletSyncStatusFromContext(ctx);
        std::string phase = "unknown";
        switch (sync_status.phase) {
            case dinero::SyncPhase::IBD:
                phase = "ibd";
                break;
            case dinero::SyncPhase::CATCHING_UP:
                phase = "catching_up";
                break;
            case dinero::SyncPhase::STEADY_STATE:
                phase = "steady_state";
                break;
            default:
                break;
        }

        sync_obj["phase"] = phase;
        sync_obj["phase_name"] = sync_status.GetPhaseName();
        sync_obj["is_synced"] = sync_status.IsFullySynced();
        sync_obj["overall_progress"] = sync_status.overall_progress;
        sync_obj["overall_progress_percent"] = sync_status.overall_progress * 100.0;
        sync_obj["chain_height"] = static_cast<Json::UInt64>(sync_status.chain_height);
        sync_obj["headers_synced"] = static_cast<Json::UInt64>(sync_status.headers_synced);
        sync_obj["headers_total"] = static_cast<Json::UInt64>(sync_status.headers_total);
        sync_obj["blocks_synced"] = static_cast<Json::UInt64>(sync_status.blocks_synced);
        sync_obj["blocks_total"] = static_cast<Json::UInt64>(sync_status.blocks_total);
        sync_obj["wallet_scan_height"] = static_cast<Json::UInt64>(sync_status.wallet_scan_height);
        sync_obj["wallet_scan_progress"] = sync_status.wallet_scan_progress();
    } catch (const std::exception& e) {
        sync_obj["error"] = std::string("Failed to build sync snapshot: ") + e.what();
    }

    const auto proof_context = din::BuildUtreexoProofContext(ctx);

    din::Json balances;
    balances["confirmed"] = 0.0;
    balances["unconfirmed"] = 0.0;
    balances["immature"] = 0.0;
    balances["locked"] = 0.0;
    balances["total"] = 0.0;
    balances["spendable"] = 0.0;
    balances["utxo_count"] = 0;

    din::Json balances_breakdown;
    balances_breakdown["spendable"] = 0.0;
    balances_breakdown["pending"] = 0.0;
    balances_breakdown["unspendable"] = 0.0;
    balances["breakdown"] = balances_breakdown;

    din::Json receive_obj;
    receive_obj["current_address"] = "";
    receive_obj["current_path"] = "";
    receive_obj["known_address_count"] = 0;
    receive_obj["funded_address_count"] = 0;

    din::Json addresses_obj;
    addresses_obj["funded"] = din::arr();

    din::Json history_obj;
    history_obj["count"] = 0;
    history_obj["items"] = din::arr();

    if (!scoped_addresses.empty()) {
        if (!ctx.daemon || !ctx.daemon->chainstate) {
            result["error"] = "Daemon/chainstate not available";
            return result;
        }
        auto* chain_db = ctx.daemon->chainstate->GetChainDB();
        if (!chain_db) {
            result["error"] = "ChainDB not initialized";
            return result;
        }

        if (params.isObject() &&
            params.isMember("current_address") &&
            params["current_address"].isString()) {
            receive_obj["current_address"] = params["current_address"].asString();
        }

        receive_obj["known_address_count"] = static_cast<Json::UInt64>(scoped_addresses.size());
        wallet_obj["address_count"] = static_cast<Json::UInt64>(scoped_addresses.size());

        int64_t aggregate_unconfirmed_una = 0;
        uint64_t aggregate_confirmed_una = 0;
        uint64_t aggregate_total_una = 0;
        uint64_t funded_count = 0;

        struct FundedAddressEntry {
            uint64_t total_una = 0;
            din::Json json;
        };

        std::vector<FundedAddressEntry> funded_entries;

        std::unordered_set<std::string> outgoing_txids;
        std::vector<din::Json> history_items;

        din::Json batch_params;
        batch_params["addresses"] = din::arr();
        batch_params["history_count"] = history_count;
        for (const auto& entry : scoped_addresses) {
            batch_params["addresses"].append(entry.address);
        }
        const auto batch_response = din::rpc_getaddressbatch(ctx, batch_params);
        if (batch_response.isMember("error")) {
            result["error"] = "Failed to aggregate scoped address snapshot";
            result["detail"] = batch_response["error"];
            return result;
        }
        const auto& batch_addresses = batch_response["addresses"];

        for (const auto& scoped_entry : scoped_addresses) {
            if (!batch_addresses.isObject() || !batch_addresses.isMember(scoped_entry.address)) {
                result["error"] = "Batch result missing address " + scoped_entry.address;
                return result;
            }
            const auto& balance_response = batch_addresses[scoped_entry.address];

            const uint64_t confirmed_una = ParseUnsignedUnaField(balance_response["confirmed"]);
            const int64_t unconfirmed_una = ParseSignedUnaField(balance_response["unconfirmed"]);
            const uint64_t total_una = balance_response.isMember("estimated_balance")
                ? ParseUnsignedUnaField(balance_response["estimated_balance"])
                : ApplySignedUnaDelta(confirmed_una, unconfirmed_una);

            aggregate_confirmed_una += confirmed_una;
            aggregate_unconfirmed_una += unconfirmed_una;
            aggregate_total_una += total_una;

            if (total_una > 0 || confirmed_una > 0) {
                din::Json addr_obj = scoped_entry.metadata;
                addr_obj["address"] = scoped_entry.address;
                addr_obj["balance_una"] = static_cast<Json::UInt64>(total_una);
                addr_obj["confirmed_una"] = static_cast<Json::UInt64>(confirmed_una);
                addr_obj["unconfirmed_una"] = static_cast<Json::Int64>(unconfirmed_una);
                addr_obj["spendable_una"] = static_cast<Json::UInt64>(confirmed_una);
                addr_obj["balance"] = static_cast<double>(total_una) /
                    static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN);
                addr_obj["confirmed"] = static_cast<double>(confirmed_una) /
                    static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN);
                addr_obj["unconfirmed"] = static_cast<double>(unconfirmed_una) /
                    static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN);
                addr_obj["spendable"] = static_cast<double>(confirmed_una) /
                    static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN);
                funded_entries.push_back({total_una, addr_obj});
                ++funded_count;
            }

            if (receive_obj["current_address"].isString() &&
                receive_obj["current_address"].asString() == scoped_entry.address &&
                scoped_entry.metadata.isMember("path") &&
                scoped_entry.metadata["path"].isString()) {
                receive_obj["current_path"] = scoped_entry.metadata["path"].asString();
            }

            const auto txs = balance_response["transactions"];
            if (!txs.isArray()) {
                continue;
            }

            for (const auto& tx : txs) {
                const std::string txid = tx.isMember("txid") && tx["txid"].isString()
                    ? tx["txid"].asString()
                    : "";
                std::string category = tx.isMember("type") && tx["type"].isString()
                    ? tx["type"].asString()
                    : "receive";
                const int confirmations =
                    tx.isMember("confirmations") && tx["confirmations"].isInt()
                        ? tx["confirmations"].asInt()
                        : 0;
                const bool is_outgoing = category == "send" || category == "spend";
                const std::string privacy_flow =
                    tx.isMember("privacy_flow") && tx["privacy_flow"].isString()
                        ? tx["privacy_flow"].asString()
                        : "transparent";
                const bool amount_hidden =
                    tx.isMember("amount_hidden") && tx["amount_hidden"].isBool()
                        ? tx["amount_hidden"].asBool()
                        : false;

                // Prefer the coinbase flag the getaddresshistory entry now carries
                // (derived from the block, no txindex). Fall back to a chain lookup
                // for nodes/entries that predate the flag (only works with txindex).
                bool is_coinbase = false;
                if (!is_outgoing) {
                    if (tx.isMember("is_coinbase") && tx["is_coinbase"].isBool()) {
                        is_coinbase = tx["is_coinbase"].asBool();
                    } else if (txid.size() == 64) {
                        auto tx_result = chain_db->getTransaction(dinero::uint256::FromHexUnsafe(txid));
                        if (tx_result.ok()) {
                            is_coinbase = tx_result.value().IsCoinbase();
                        }
                    }
                }

                std::string normalized_category;
                std::string normalized_type;
                if (is_outgoing) {
                    normalized_category = "send";
                    normalized_type = "sent";
                    outgoing_txids.insert(txid);
                } else if (is_coinbase || category == "generate" || category == "immature" ||
                           category == "mining" || category == "coinbase") {
                    normalized_category = confirmations >= 100 ? "generate" : "immature";
                    normalized_type = "mined";
                } else {
                    normalized_category = "receive";
                    normalized_type = "received";
                }

                din::Json tx_obj;
                tx_obj["txid"] = tx["txid"];
                tx_obj["address"] = scoped_entry.address;
                tx_obj["privacy_flow"] = privacy_flow;
                tx_obj["classification"] = privacy_flow;
                tx_obj["has_confidential_activity"] =
                    tx.isMember("has_confidential_activity") && tx["has_confidential_activity"].isBool()
                        ? tx["has_confidential_activity"].asBool()
                        : (privacy_flow != "transparent");
                tx_obj["amount_hidden"] = amount_hidden;
                if (amount_hidden) {
                    tx_obj["display_amount"] =
                        tx.isMember("display_amount") && tx["display_amount"].isString()
                            ? tx["display_amount"].asString()
                            : "confidential";
                } else {
                    tx_obj["amount_una"] = tx["amount"];
                    tx_obj["amount"] = static_cast<double>(ParseUnsignedUnaField(tx["amount"])) /
                        static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN);
                    if (tx.isMember("amount_din")) {
                        tx_obj["display_amount"] = tx["amount_din"];
                    }
                }
                tx_obj["confirmations"] = tx["confirmations"];
                tx_obj["category"] = normalized_category;
                tx_obj["type"] = normalized_type;
                tx_obj["is_coinbase"] = is_coinbase;
                if (tx.isMember("height")) {
                    tx_obj["height"] = tx["height"];
                }
                if (tx.isMember("time")) {
                    tx_obj["time"] = tx["time"];
                }
                history_items.push_back(tx_obj);
            }
        }

        std::sort(funded_entries.begin(), funded_entries.end(),
                  [](const FundedAddressEntry& lhs, const FundedAddressEntry& rhs) {
                      if (lhs.total_una != rhs.total_una) {
                          return lhs.total_una > rhs.total_una;
                      }
                      return lhs.json["address"].asString() < rhs.json["address"].asString();
                  });

        receive_obj["funded_address_count"] = static_cast<Json::UInt64>(funded_count);
        for (size_t i = 0; i < funded_entries.size() &&
                           i < static_cast<size_t>(funded_address_limit); ++i) {
            addresses_obj["funded"].append(funded_entries[i].json);
        }

        std::sort(history_items.begin(), history_items.end(),
                  [](const din::Json& lhs, const din::Json& rhs) {
                      const auto lhs_height = lhs.isMember("height") && lhs["height"].isInt()
                          ? lhs["height"].asInt()
                          : 0;
                      const auto rhs_height = rhs.isMember("height") && rhs["height"].isInt()
                          ? rhs["height"].asInt()
                          : 0;
                      if (lhs_height != rhs_height) {
                          return lhs_height > rhs_height;
                      }
                      const auto lhs_time = lhs.isMember("time") && lhs["time"].isNumeric()
                          ? lhs["time"].asDouble()
                          : 0.0;
                      const auto rhs_time = rhs.isMember("time") && rhs["time"].isNumeric()
                          ? rhs["time"].asDouble()
                          : 0.0;
                      if (lhs_time != rhs_time) {
                          return lhs_time > rhs_time;
                      }
                      const auto lhs_txid = lhs.isMember("txid") && lhs["txid"].isString()
                          ? lhs["txid"].asString()
                          : "";
                      const auto rhs_txid = rhs.isMember("txid") && rhs["txid"].isString()
                          ? rhs["txid"].asString()
                          : "";
                      return lhs_txid < rhs_txid;
                  });

        std::set<std::string> seen_history_keys;
        for (const auto& item : history_items) {
            const auto txid = item["txid"].asString();
            const auto address = item["address"].asString();
            const auto category = item["category"].asString();
            if (category != "send" && outgoing_txids.count(txid) > 0) {
                continue;
            }

            const std::string key =
                ToLowerCopy(txid) + "|" + ToLowerCopy(address) + "|" + ToLowerCopy(category);
            if (!seen_history_keys.insert(key).second) {
                continue;
            }

            history_obj["items"].append(item);
            if (static_cast<int>(history_obj["items"].size()) >= history_count) {
                break;
            }
        }

        history_obj["count"] = static_cast<Json::UInt64>(history_obj["items"].size());
        balances["confirmed_una"] = static_cast<Json::UInt64>(aggregate_confirmed_una);
        balances["unconfirmed_una"] = static_cast<Json::Int64>(aggregate_unconfirmed_una);
        balances["total_una"] = static_cast<Json::UInt64>(aggregate_total_una);
        balances["spendable_una"] = static_cast<Json::UInt64>(aggregate_confirmed_una);
        balances["confirmed"] = static_cast<double>(aggregate_confirmed_una) /
            static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN);
        balances["unconfirmed"] = static_cast<double>(aggregate_unconfirmed_una) /
            static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN);
        balances["immature"] = 0.0;
        balances["locked"] = 0.0;
        balances["total"] = static_cast<double>(aggregate_total_una) /
            static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN);
        balances["spendable"] = static_cast<double>(aggregate_confirmed_una) /
            static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN);
        balances["utxo_count"] = static_cast<Json::UInt64>(0);
        balances["funded_address_count"] = static_cast<Json::UInt64>(funded_count);
        balances["breakdown"]["spendable"] = balances["spendable"];
        balances["breakdown"]["pending"] = balances["unconfirmed"];
        balances["breakdown"]["unspendable"] = 0.0;

        result["wallet"] = wallet_obj;
        result["sync"] = sync_obj;
        result["balances"] = balances;
        result["receive"] = receive_obj;
        result["addresses"] = addresses_obj;
        result["history"] = history_obj;
        result["proof_context"] = proof_context;
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    wallet_obj["loaded"] = wallet_service->hasActiveWallet();
    wallet_obj["name"] = wallet_service->hasActiveWallet() ? wallet_service->getCurrentWalletName() : "";

    if (!wallet_service->hasActiveWallet()) {
        result["wallet"] = wallet_obj;
        result["sync"] = sync_obj;
        result["balances"] = balances;
        result["receive"] = receive_obj;
        result["addresses"] = addresses_obj;
        result["history"] = history_obj;
        result["proof_context"] = proof_context;
        return result;
    }

    try {
        if (const auto refusal = ImportedRuntimeBalanceRefusal(ctx)) return *refusal;
        auto& mgr = wallet_service->get();
        wallet_obj["name"] = mgr.current();
        wallet_obj["encrypted"] = mgr.isWalletEncrypted();
        wallet_obj["locked"] = mgr.isWalletLocked();
        wallet_obj["unlocked"] = !mgr.isWalletLocked();
        wallet_obj["hd_enabled"] = (mgr.getHDWallet() != nullptr);

        const auto summary = ReadCurrentWalletBalanceSummary(ctx, wallet_service);
        const auto& balance = summary.balance;
        const bool transparent_only = ReadLegacyTransparentScope(wallet_service, summary.wallet_name) ==
            dinero::WalletManager::LegacyTransparentState::Complete;
        wallet_obj["name"] = summary.wallet_name;
        if (transparent_only) MarkLegacyTransparentLimitedScope(wallet_obj);
        balances["reservation_status"] = ReservationStatusName(summary.reservations);
        balances["confirmed"] = balance.confirmed;
        balances["unconfirmed"] = balance.unconfirmed;
        balances["immature"] = balance.immature;
        balances["locked"] = ReservationAmount(summary.locked);
        balances["total"] = balance.total;
        balances["spendable"] = transparent_only ? din::Json(Json::nullValue) : ReservationAmount(summary.available_confirmed);
        balances["utxo_count"] = balance.utxo_count;
        balances["immature_utxo_count"] = balance.immature_utxo_count;
        balances["breakdown"]["spendable"] = transparent_only ? din::Json(Json::nullValue) : ReservationAmount(summary.available_confirmed);
        balances["breakdown"]["pending"] = balance.unconfirmed;
        balances["breakdown"]["unspendable"] = ReservationAmount(summary.unavailable_confirmed_and_immature);

        const auto addresses = mgr.listAddresses(true);
        receive_obj["known_address_count"] = static_cast<Json::UInt64>(addresses.size());

        struct FundedAddressEntry {
            double total = 0.0;
            din::Json json;
        };

        std::vector<FundedAddressEntry> funded_entries;
        bool have_receive_address = false;
        int best_receive_account = -1;
        int best_receive_index = -1;
        int best_receive_change = 99;

        auto build_path = [](const dinero::AddressRow& addr_row) -> std::string {
            if (addr_row.account < 0) {
                return "imported";
            }
            const bool is_taproot = AddressRowIsTaproot(addr_row);
            const int purpose = is_taproot ? 86 : 84;
            return BuildStandardDerivationPath(
                static_cast<uint32_t>(purpose),
                addr_row.account,
                addr_row.change,
                addr_row.index);
        };

        for (const auto& addr_row : addresses) {
            if (addr_row.account >= 0 && addr_row.change == 0) {
                if (!have_receive_address ||
                    addr_row.account > best_receive_account ||
                    (addr_row.account == best_receive_account && addr_row.index > best_receive_index) ||
                    (addr_row.account == best_receive_account &&
                     addr_row.index == best_receive_index &&
                     addr_row.change < best_receive_change)) {
                    have_receive_address = true;
                    best_receive_account = addr_row.account;
                    best_receive_index = addr_row.index;
                    best_receive_change = addr_row.change;
                    receive_obj["current_address"] = addr_row.address;
                    receive_obj["current_path"] = build_path(addr_row);
                }
            }

            auto addr_balance = addr_row.script_pubkey.empty()
                ? mgr.getAddressBalance(addr_row.address)
                : mgr.getScriptPubKeyBalance(addr_row.script_pubkey);

            if (addr_balance.total <= 0.0) {
                continue;
            }

            din::Json addr_obj;
            addr_obj["address"] = addr_row.address;
            if (addr_row.label) {
                addr_obj["label"] = *addr_row.label;
            }
            addr_obj["account"] = addr_row.account;
            addr_obj["change"] = addr_row.change;
            addr_obj["index"] = addr_row.index;
            addr_obj["external"] = addr_row.external;
            addr_obj["type"] = addr_row.type;
            addr_obj["path"] = build_path(addr_row);
            if (!addr_row.script_pubkey.empty()) {
                addr_obj["scriptPubKey"] = addr_row.script_pubkey;
            }
            addr_obj["balance"] = addr_balance.total;
            addr_obj["confirmed"] = addr_balance.confirmed;
            addr_obj["unconfirmed"] = addr_balance.unconfirmed;
            addr_obj["immature"] = addr_balance.immature;
            std::vector<uint8_t> exact_script;
            const bool known_script = util::unhex(addr_row.script_pubkey, exact_script) && !exact_script.empty();
            const auto available = summary.available_by_script.find(known_script ? util::hex(exact_script) : "");
            addr_obj["spendable"] = transparent_only || available == summary.available_by_script.end()
                ? din::Json(Json::nullValue) : din::Json(available->second);
            addr_obj["reservation_status"] = ReservationStatusName(summary.reservations);
            addr_obj["utxo_count"] = addr_balance.utxo_count;

            funded_entries.push_back(FundedAddressEntry{
                addr_balance.total,
                addr_obj
            });
        }

        std::sort(funded_entries.begin(), funded_entries.end(),
                  [](const FundedAddressEntry& lhs, const FundedAddressEntry& rhs) {
                      if (lhs.total != rhs.total) {
                          return lhs.total > rhs.total;
                      }
                      return lhs.json["address"].asString() < rhs.json["address"].asString();
                  });

        receive_obj["funded_address_count"] = static_cast<Json::UInt64>(funded_entries.size());
        for (size_t i = 0; i < funded_entries.size() &&
                           i < static_cast<size_t>(funded_address_limit); ++i) {
            addresses_obj["funded"].append(funded_entries[i].json);
        }

        const auto tx_history = mgr.getTransactionHistory(history_count, 0);
        history_obj["count"] = static_cast<Json::UInt64>(tx_history.size());
        for (const auto& tx : tx_history) {
            din::Json tx_obj;
            tx_obj["txid"] = tx.txid;
            tx_obj["address"] = tx.address;
            tx_obj["amount"] = tx.amount;
            tx_obj["confirmations"] = tx.confirmations;
            tx_obj["category"] = tx.category;
            tx_obj["type"] = NormalizeWalletTxType(tx);
            tx_obj["time"] = static_cast<double>(tx.time);
            tx_obj["label"] = tx.label;
            tx_obj["is_coinbase"] = tx.is_coinbase;
            tx_obj["height"] = tx.height;
            PopulateWalletHistoryMetadata(tx_obj, tx);
            history_obj["items"].append(tx_obj);
        }
        if (RefuseAfterLegacyTransparentRead(ctx, wallet_service, result)) return result;
    } catch (const LegacyBalanceNotCurrent& e) {
        MarkLegacyBalanceNotCurrent(result, e);
        return result;
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to build wallet snapshot: ") + e.what();
        return result;
    }

    result["wallet"] = wallet_obj;
    result["sync"] = sync_obj;
    result["balances"] = balances;
    result["receive"] = receive_obj;
    result["addresses"] = addresses_obj;
    result["history"] = history_obj;
    result["proof_context"] = proof_context;
    return result;
}

/**
 * wallet.estimatefee - Estimate transaction fee for confirmation target
 *
 * Phase 35.1: Wallet Introspection & UX - Fee introspection helper
 *
 * Convenience wrapper for mempool fee estimation from wallet context.
 * Pure read-only operation - delegates to mempool fee estimator.
 *
 * Parameters:
 * - conf_target (optional): Target confirmation blocks (default: 6)
 *
 * Returns:
 * {
 *   "feerate": <una/vB>,
 *   "feerate_din_kb": <DIN/kB>,
 *   "blocks": <confirmation target>,
 *   "confidence": "high|medium|low",
 *   "source": "historical_data|mempool_analysis|fallback"
 * }
 */
din::Json rpc_context_wallet_estimatefee(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    // Parse confirmation target
    int conf_target = 6;  // Default: medium priority
    if (!params.empty() && params[0].is<int>()) {
        conf_target = params[0].as<int>();
        if (conf_target < 1) conf_target = 1;
        if (conf_target > 1008) conf_target = 1008;
    }

    // Validate mempool service available
    if (!ctx.daemon || !ctx.daemon->mempool) {
        result["error"] = "Mempool service not available";
        result["feerate"] = 1.0;  // Fallback minimum
        result["source"] = "fallback";
        return result;
    }

    try {
        auto mempool_service = std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool);
        if (!mempool_service) {
            result["error"] = "Failed to cast mempool service";
            result["feerate"] = 1.0;
            result["source"] = "fallback";
            return result;
        }

        auto& mempool = mempool_service->mempool();
        auto& fee_estimator = mempool.getFeeEstimator();

        // Try to get estimate from historical data
        auto estimate = fee_estimator.estimateFee(static_cast<uint32_t>(conf_target));

        if (estimate.has_value()) {
            // Got reliable estimate from confirmation history
            double feerate_una_vb = estimate.value();

            // Convert to DIN/kB for Bitcoin Core compatibility
            double feerate_din_kb = feerate_una_vb * 1000.0 / 1e8;

            result["feerate"] = feerate_una_vb;           // una/vB (preferred)
            result["feerate_din_kb"] = feerate_din_kb;    // DIN/kB (Bitcoin compat)
            result["blocks"] = conf_target;
            result["confidence"] = "high";
            result["source"] = "historical_data";
        } else {
            // Insufficient historical data - use mempool analysis
            auto stats = mempool.getStats();
            double feerate_una_vb = 1.0;  // Minimum fallback

            if (stats.tx_count > 0 && stats.total_fees > 0) {
                // Estimate based on current mempool
                double avg_fee_rate = static_cast<double>(stats.total_fees) / static_cast<double>(stats.total_size);
                feerate_una_vb = std::max(1.0, avg_fee_rate);
            }

            double feerate_din_kb = feerate_una_vb * 1000.0 / 1e8;

            result["feerate"] = feerate_una_vb;
            result["feerate_din_kb"] = feerate_din_kb;
            result["blocks"] = conf_target;
            result["confidence"] = (stats.tx_count > 10) ? "medium" : "low";
            result["source"] = "mempool_analysis";
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Fee estimation failed: ") + e.what();
        result["feerate"] = 1.0;
        result["source"] = "fallback";
    }

    return result;
}

/**
 * wallet.getnewaddress - Generate new receiving address
 *
 * Supports "taproot"/"p2tr" (Taproot P2TR) and "p2mr" (v7 post-quantum).
 * P2MR dispatches through the RPC registry to wallet.getnewp2mraddress
 * with an auto-incremented address_index.
 */
din::Json rpc_context_wallet_getnewaddress(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    if (!wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        // #939 phase 2: a native v3 wallet issues from its sealed pool; every
        // other address mutation keeps the refusal below.
        if (NativeV3PoolWallet(ctx, wallet_service))
            return NativeV3PoolGetNewAddress(ctx, wallet_service, params);
        if (RefuseIfLegacyTransparentAddressMutation(ctx, wallet_service, result)) return result;
        std::string label = "";
        std::string address_type = "taproot";

        // Parse params: wallet.getnewaddress [address_type] [label]
        std::string normalized;
        if (!params.empty() && params[0].is<std::string>()) {
            std::string requested = params[0].as<std::string>();
            for (char c : requested) {
                normalized += std::tolower(static_cast<unsigned char>(c));
            }
        }
        if (params.size() >= 2 && params[1].is<std::string>()) {
            label = params[1].as<std::string>();
        }

        // Receive-scheme policy: if no explicit type was requested, consult
        // the wallet's "receive_default" setting. Values: "taproot" (default),
        // "p2mr", "split". "split" alternates between Taproot and P2MR on
        // successive calls — simple hedging without user intervention.
        if (normalized.empty()) {
            std::string policy = wallet_service->get().getSetting("receive_default", "");
            if (policy == "p2mr") {
                normalized = "p2mr";
            } else if (policy == "split") {
                // Alternate: even call count → taproot, odd → p2mr.
                // Count is derived from the parity of total addresses.
                auto store = std::make_unique<dinero::wallet::V7P2MRStore>();
                const std::string sp = wallet_service->get().GetV7P2MRStorePath();
                size_t p2mr_count = 0;
                if (!sp.empty()) {
                    if (store->Open(sp) == dinero::wallet::V7P2MRStore::OpenResult::Ok) {
                        p2mr_count = store->ListByWallet(dinero::WalletManager::kOpenWalletId).size();
                    }
                }
                int tap_count = wallet_service->get().getNextAddressIndex(0, 0);
                normalized = ((tap_count + p2mr_count) % 2 == 0) ? "taproot" : "p2mr";
            }
            // else: default "taproot" — normalized stays empty, falls through
        }

        // v7 P2MR (post-quantum): dispatch through the RPC registry to
        // wallet.getnewp2mraddress with auto-incremented address_index.
        // The store's row count gives the next index.
        if (normalized == "p2mr" || normalized == "p2mr_v3") {
            auto store = std::make_unique<dinero::wallet::V7P2MRStore>();
            const std::string store_path = wallet_service->get().GetV7P2MRStorePath();
            if (store_path.empty() ||
                store->Open(store_path) != dinero::wallet::V7P2MRStore::OpenResult::Ok) {
                result["error"] = "v7 P2MR store not available";
                return result;
            }
            int next_idx = static_cast<int>(store->ListByWallet(dinero::WalletManager::kOpenWalletId).size());

            din::Json p2mr_params;
            p2mr_params["account"]       = 0;
            p2mr_params["change"]        = 0;
            p2mr_params["address_index"] = next_idx;
            p2mr_params["leaf_index"]    = 0;
            p2mr_params["label"]         = label;

            auto* handler = g_rpcRegistry.lookup("wallet.getnewp2mraddress");
            if (!handler) {
                result["error"] = "wallet.getnewp2mraddress handler not registered";
                return result;
            }
            return (*handler)(ctx, p2mr_params);
        }

        // Taproot (default): accept taproot aliases, reject legacy/segwit.
        if (!normalized.empty() &&
            normalized != "taproot" &&
            normalized != "p2tr" &&
            normalized != "bech32m" &&
            normalized != "witness_v1_taproot") {
            result["error"] = "Unsupported address_type. Use 'taproot', 'p2tr', or 'p2mr'";
            return result;
        }

        std::string address = wallet_service->get().getNewAddress(label, address_type);
        if (address.empty()) {
            const bool locked = wallet_service->get().isWalletLocked();
            result["error"] = locked
                ? "Failed to generate address: wallet is locked"
                : "Failed to generate address: wallet returned empty address (seed unavailable or wallet not initialized)";
            result["address_type"] = address_type;
            result["rpc_schema"] = "din.wallet.v1";
            if (ctx.logger) {
                ctx.logger->error("[wallet.getnewaddress] Failed: empty address returned (locked=" +
                                  std::string(locked ? "true" : "false") + ")");
            }
            return result;
        }

        result["address"] = address;
        result["address_type"] = address_type;
        result["rpc_schema"] = "din.wallet.v1";

        // Use context logger instead of global logger
        if (ctx.logger) {
            ctx.logger->info("[wallet.getnewaddress] Generated new " + address_type + " address: " + address);
        }
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to generate address: ") + e.what();
        // Log error via context logger
        if (ctx.logger) {
            ctx.logger->error("[wallet.getnewaddress] Failed: " + std::string(e.what()));
        }
    }

    return result;
}

/**
 * wallet.listaddresses - List all wallet addresses
 *
 * OLD: dinero::legacy::g_wallet_manager()->listAddresses()
 * NEW: ctx.daemon->wallet->get().listAddresses()
 */
din::Json rpc_context_wallet_listaddresses(const ExecutionContext& ctx, const din::Json& params) {
    (void)params;
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    if (!wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) return result;
        auto addresses = wallet_service->get().listAddresses(true);
        din::Json addr_array = din::arr();
        const bool transparent_only = ReadLegacyTransparentScope(wallet_service,
            wallet_service->getCurrentWalletName()) ==
            dinero::WalletManager::LegacyTransparentState::Complete;
        // #939 phase 2: a native v3 wallet's unissued receive pool and unused
        // change chain are prepared scripts, not addresses the user was given.
        // Any pooled script that has received coins is always listed, so the
        // listed balances add up to the wallet balance.
        const auto hidden = NativeV3PoolWallet(ctx, wallet_service)
            ? wallet_service->get().nativePoolHiddenAddresses() : std::set<std::string>{};

        auto build_path = [](const dinero::AddressRow& addr_row) -> std::string {
            if (addr_row.account < 0) {
                return "imported";
            }
            const bool is_taproot = AddressRowIsTaproot(addr_row);
            const int purpose = is_taproot ? 86 : 84;
            return BuildStandardDerivationPath(
                static_cast<uint32_t>(purpose),
                addr_row.account,
                addr_row.change,
                addr_row.index);
        };

        for (const auto& addr_row : addresses) {
            if (hidden.count(addr_row.address)) continue;
            din::Json addr_obj;
            auto balance = addr_row.script_pubkey.empty()
                               ? wallet_service->get().getAddressBalance(addr_row.address)
                               : wallet_service->get().getScriptPubKeyBalance(addr_row.script_pubkey);

            addr_obj["address"] = addr_row.address;
            if (addr_row.label) {
                addr_obj["label"] = *addr_row.label;
            }
            addr_obj["account"] = addr_row.account;
            addr_obj["change"] = addr_row.change;
            addr_obj["index"] = addr_row.index;
            addr_obj["external"] = addr_row.external;
            addr_obj["type"] = addr_row.type;
            if (!addr_row.script_pubkey.empty()) {
                addr_obj["scriptPubKey"] = addr_row.script_pubkey;
            }
            addr_obj["path"] = build_path(addr_row);
            addr_obj["balance"] = balance.total;
            addr_obj["confirmed"] = balance.confirmed;
            addr_obj["unconfirmed"] = balance.unconfirmed;
            addr_obj["immature"] = balance.immature;
            addr_obj["spendable"] = transparent_only
                ? din::Json(Json::nullValue) : din::Json(balance.spendable);
            addr_obj["utxo_count"] = balance.utxo_count;
            addr_array.append(addr_obj);
        }

        // v7: P2MR addresses live in V7P2MRStore (separate SQLite DB) and are
        // not in the legacy `addresses` table. Merge them in so wallet.listaddresses
        // is the single source of truth for the wallet's receive set.
        const std::string p2mr_store_path = wallet_service->get().GetV7P2MRStorePath();
        // The v3 receipt covers only enrolled transparent wallet paths. This
        // separate store is neither part of that receipt nor read-only on
        // Open(), so do not merge it into a recovered v3 address inventory.
        if (!transparent_only && !p2mr_store_path.empty()) {
            dinero::wallet::V7P2MRStore p2mr_store;
            if (p2mr_store.Open(p2mr_store_path) ==
                dinero::wallet::V7P2MRStore::OpenResult::Ok) {
                for (const auto& p2mr : p2mr_store.ListByWallet(1)) {
                    din::Json addr_obj;
                    // Wallet UTXOs are indexed by canonical scriptPubKey, not by
                    // the human-readable din1r address.  Querying by address here
                    // therefore reported zero for otherwise spendable P2MR coins.
                    const auto script_pubkey =
                        dinero::wallet::BuildP2MRScriptPubKey(p2mr.merkle_root);
                    const std::string script_pubkey_hex = BytesToHex(script_pubkey);
                    auto balance = wallet_service->get().getScriptPubKeyBalance(script_pubkey_hex);
                    if (hidden.count(p2mr.address) && balance.utxo_count == 0) continue;
                    addr_obj["address"]    = p2mr.address;
                    if (!p2mr.label.empty()) {
                        addr_obj["label"]  = p2mr.label;
                    }
                    // P2MR rows don't carry HD account/change in the store; we
                    // expose the leaf_index as `index` and zero the rest so the
                    // existing UI sort/group logic keeps working.
                    addr_obj["account"]    = 0;
                    addr_obj["change"]     = 0;
                    addr_obj["index"]      = static_cast<int64_t>(p2mr.leaf_index);
                    addr_obj["external"]   = true;
                    addr_obj["type"]       = "p2mr";
                    addr_obj["scriptPubKey"] = script_pubkey_hex;
                    addr_obj["path"]       = p2mr.derivation_path;
                    addr_obj["balance"]    = balance.total;
                    addr_obj["confirmed"]  = balance.confirmed;
                    addr_obj["unconfirmed"]= balance.unconfirmed;
                    addr_obj["immature"]   = balance.immature;
                    addr_obj["spendable"]  = transparent_only
                        ? din::Json(Json::nullValue) : din::Json(balance.spendable);
                    addr_obj["utxo_count"] = balance.utxo_count;
                    addr_array.append(addr_obj);
                }
            }
        }

        if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) return result;
        result = addr_array;
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to list addresses: ") + e.what();
    }

    return result;
}

/**
 * wallet.listunspent - List unspent transaction outputs
 *
 * OLD: dinero::legacy::g_wallet_manager()->listUnspentUTXOs()
 * NEW: ctx.daemon->wallet->get().listUnspentUTXOs()
 */
din::Json rpc_context_wallet_listunspent(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    try {
        if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) return result;
        int min_conf = 1;
        int max_conf = 9999999;

        if (params.size() >= 1 && params[0].is<int>()) {
            min_conf = params[0].as<int>();
        }
        if (params.size() >= 2 && params[1].is<int>()) {
            max_conf = params[1].as<int>();
        }

        // Retain each service through result construction. These owners pin
        // lifetimes; they do not certify a canonical or complete wallet view.
        auto wallet_use = dinero::WalletService::AcquireWalletUse(wallet_service);
        auto& mgr = wallet_use->Wallet();
        uint64_t session = 0;
        std::string wallet_name;
        {
            auto lease = mgr.AcquireDatabaseLease();
            session = lease->Session();
            wallet_name = lease->WalletName();
            if (wallet_name.empty() || (!ctx.walletName.empty() && ctx.walletName != wallet_name))
                throw std::runtime_error("Wallet request selection changed");
        }
        auto chainstate = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (ctx.daemon->chainstate && !chainstate)
            throw std::runtime_error("Wallet chainstate owner unavailable");
        auto index_use = chainstate
            ? dinero::ChainstateService::AcquireWalletIndexUse(chainstate) : nullptr;
        std::shared_ptr<const dinero::RuntimeFundingCandidates> funding;
        if(chainstate){
            const auto data=chainstate->getRuntimeFundingCandidates(mgr,session);
            if(!data.ok())throw std::runtime_error("Authenticated post-base funding source unavailable");
            funding=*data; // DATA only, never a replacement coin/index baseline.
        }
        std::unique_ptr<dinero::MempoolService::PoolUse> pool_use;
        uint32_t target_height = 0;
        if (chainstate) {
            auto selected = chainstate->AcquireBlockIngressActivationLock();
            target_height = chainstate->getBlockHeight();
            if (ctx.daemon->mempool)
                pool_use = dinero::MempoolService::AcquirePoolUse(
                    std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool));
        } else if (ctx.daemon->mempool) {
            throw std::runtime_error("Wallet pool requires a selected-chain owner");
        }
        // The worker must be able to acquire wallet/chain locks while catching
        // up. Recheck the selected wallet after this existing bounded wait.
        if (chainstate && !funding)
            mgr.WaitForHeight(target_height, std::chrono::milliseconds(5000));
        auto lease = mgr.AcquireDatabaseLease();
        if (lease->Session() != session || lease->WalletName() != wallet_name)
            throw std::runtime_error("Wallet request selection changed");
        const bool transparent_only = lease->LegacyTransparentState() ==
            dinero::WalletManager::LegacyTransparentState::Complete;
        lease.reset();
        if (mgr.getUTXOIndex() && (!index_use || mgr.getUTXOIndex() != &index_use->Index()))
            throw std::runtime_error("Wallet index owner does not match selected wallet");
        std::optional<dinero::MempoolWalletView> mempool_view;
        if (pool_use) mempool_view.emplace(pool_use->Pool());
        const dinero::Mempool* mempool = pool_use ? &pool_use->Pool() : nullptr;

        auto utxos = mgr.listUnspentUTXOs(min_conf, max_conf,
                                          mempool_view ? &*mempool_view : nullptr);
        if(funding){
            utxos.erase(std::remove_if(utxos.begin(),utxos.end(),[&](const auto& coin){
                return funding->unavailable.contains(dinero::OutPoint(dinero::TxId(dinero::uint256::FromHexUnsafe(coin.txid)),coin.vout));
            }),utxos.end());
            for(const auto& coin:funding->coins){
                if(mempool&&mempool->isOutputSpentInMempool(coin.point))continue;
                const auto id=coin.point.txid.AsUint256().GetHex(),script=util::hex(coin.script);
                const auto existing=std::find_if(utxos.begin(),utxos.end(),[&](const auto& row){return row.txid==id&&row.vout==coin.point.vout;});
                if(existing!=utxos.end()){
                    if(existing->amount_una!=coin.value||existing->script_pubkey!=script||existing->height!=coin.height||existing->is_coinbase!=coin.coinbase)
                        throw std::runtime_error("Post-base funding conflicts with existing wallet DATA");
                }else{
                    dinero::WalletManager::WalletUTXO row{};row.txid=id;row.vout=coin.point.vout;row.amount_una=coin.value;
                    row.amount_din=double(coin.value)/100000000.0;row.script_pubkey=script;row.height=coin.height;row.is_coinbase=coin.coinbase;
                    utxos.push_back(std::move(row));
                }
            }
            for(auto& coin:utxos){coin.confirmations=0;coin.is_mature=false;coin.spendable=false;}
        }
        din::Json utxo_array = din::arr();
        const auto reserved = utxos.empty() ? std::set<std::string>{} : ReservedCoins(mgr);

        for (const auto& utxo : utxos) {
            din::Json utxo_obj;
            const bool solvable = mgr.hasSigningMaterialForScriptPubKey(utxo.script_pubkey);
            const bool locked = reserved.contains(utxo.txid + ":" + std::to_string(utxo.vout));
            const bool spendable = !transparent_only && utxo.spendable && solvable && !locked;

            // Phase 35: Enhanced UTXO metadata
            utxo_obj["txid"] = utxo.txid;
            utxo_obj["vout"] = static_cast<int>(utxo.vout);
            utxo_obj["address"] = utxo.address;  // Display only - NOT authoritative
            utxo_obj["scriptPubKey"] = utxo.script_pubkey;  // AUTHORITATIVE for ownership
            utxo_obj["amount"] = utxo.amount_din;  // DIN
            utxo_obj["amount_una"] = static_cast<int64_t>(utxo.amount_una);  // una
            utxo_obj["confirmations"] = utxo.confirmations;
            utxo_obj["spendable"] = spendable;
            utxo_obj["solvable"] = solvable;
            utxo_obj["safe"] = (utxo.confirmations > 0) && solvable;  // Existing recognition policy; not a readiness certificate
            utxo_obj["is_coinbase"] = utxo.is_coinbase;
            utxo_obj["is_mature"] = utxo.is_mature;
            utxo_obj["locked"] = locked;
            utxo_obj["snapshot_candidate"] = utxo.snapshot_candidate;
            if(funding){utxo_obj["candidate_only"]=true;utxo_obj["funding_source_height"]=funding->height;
                utxo_obj["funding_source_hash"]=funding->block.GetHex();utxo_obj["candidate_created_height"]=utxo.height;}

            // Parse witness version from scriptPubKey
            uint8_t witness_version = 0xFF;  // Default: legacy (non-witness)
            if (!utxo.script_pubkey.empty() && utxo.script_pubkey.size() >= 4) {
                std::string spk = utxo.script_pubkey;
                if (spk.size() >= 4) {
                    // Check first byte (witness version opcode)
                    if (spk.substr(0, 2) == "00") {
                        witness_version = 0;  // SegWit v0 (P2WPKH/P2WSH)
                    } else if (spk.substr(0, 2) == "51" && spk.size() == 68) {
                        witness_version = 1;  // Taproot (OP_1 + 32 bytes)
                    }
                }
            }
            utxo_obj["witness_version"] = static_cast<int>(witness_version);

            if (!utxo.label.empty()) {
                utxo_obj["label"] = utxo.label;
            }
            if (!utxo.derivation_path.empty()) {
                utxo_obj["derivation_path"] = utxo.derivation_path;
            }
            utxo_array.append(utxo_obj);
        }

        pool_use.reset();
        index_use.reset();
        if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) return result;
        auto closing_lease = mgr.AcquireDatabaseLease();
        if (closing_lease->Session() != session || closing_lease->WalletName() != wallet_name)
            throw std::runtime_error("Wallet request selection changed");
        result = utxo_array;
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to list UTXOs: ") + e.what();
    }

    return result;
}

/**
 * wallet.setreceivepolicy — set the default address scheme for getnewaddress.
 * Params: ["taproot"|"p2mr"|"split"]
 * "split" alternates Taproot and P2MR on successive calls.
 */
din::Json rpc_context_wallet_setreceivepolicy(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;
    if (!ctx.daemon || !ctx.daemon->wallet) { result["error"] = "Wallet not available"; return result; }
    auto ws = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!ws || !ws->hasActiveWallet()) { result["error"] = "No active wallet"; return result; }

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.setreceivepolicy <taproot|p2mr|split>";
        return result;
    }
    std::string policy = params[0].as<std::string>();
    for (auto& c : policy) c = std::tolower(static_cast<unsigned char>(c));

    if (policy != "taproot" && policy != "p2mr" && policy != "split") {
        result["error"] = "Invalid policy. Must be 'taproot', 'p2mr', or 'split'";
        return result;
    }

    ws->get().setSetting("receive_default", policy);
    result["receive_default"] = policy;
    return result;
}

/**
 * wallet.getreceivepolicy — read the current default receive scheme.
 */
din::Json rpc_context_wallet_getreceivepolicy(const ExecutionContext& ctx, const din::Json& params) {
    (void)params;
    din::Json result;
    if (!ctx.daemon || !ctx.daemon->wallet) { result["error"] = "Wallet not available"; return result; }
    auto ws = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!ws || !ws->hasActiveWallet()) { result["error"] = "No active wallet"; return result; }

    std::string policy = ws->get().getSetting("receive_default", "");
    result["receive_default"] = policy.empty() ? "taproot" : policy;
    return result;
}

/**
 * wallet.lockunspent - Lock/unlock specific UTXOs (Phase 35)
 *
 * Prevents automatic coin selection from using specific UTXOs.
 * Useful for:
 * - Preserving specific coins for future use
 * - Testing coin selection behavior
 * - Manual UTXO management
 */
din::Json rpc_context_wallet_lockunspent(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    if (!wallet_service->hasActiveWallet()) {
        result["error"] = "Wallet not loaded";
        return result;
    }

    try {
        auto& mgr = wallet_service->get();

        // Parse parameters
        bool unlock = false;
        bool has_outputs_param = false;
        din::Json outputs_array;

        if (!params.empty() && params[0].isBool()) {
            unlock = params[0].asBool();
        }

        if (params.size() > 1 && params[1].isArray()) {
            outputs_array = params[1];
            has_outputs_param = true;
        }

        // Special case: Query currently locked UTXOs (no params)
        if (params.empty()) {
            auto locked = mgr.getLockedUTXOs();
            din::Json locked_array = din::arr();
            for (const auto& outpoint : locked) {
                size_t colon_pos = outpoint.find(':');
                if (colon_pos != std::string::npos) {
                    din::Json utxo;
                    utxo["txid"] = outpoint.substr(0, colon_pos);
                    utxo["vout"] = std::stoi(outpoint.substr(colon_pos + 1));
                    locked_array.append(utxo);
                }
            }
            result["locked"] = locked_array;
            result["success"] = true;
            return result;
        }

        // Lock changes affect coin selection and must not alter a wallet whose
        // recovered coin view is receive/display-only. The no-argument query
        // above remains available.
        if (RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result)) return result;

        // Special case: Lock/unlock ALL UTXOs (empty outputs array)
        if (has_outputs_param && outputs_array.size() == 0) {
            if (unlock) {
                // Unlock all
                size_t count = mgr.unlockAllUTXOs();
                result["success"] = true;
                result["unlocked_count"] = static_cast<int>(count);
                result["locked"] = din::arr();  // Empty array
            } else {
                // Lock all - get all UTXOs and lock them
                auto utxos = mgr.listUnspentUTXOs(0, 9999999);  // All UTXOs
                for (const auto& utxo : utxos) {
                    mgr.lockUTXO(utxo.txid, utxo.vout);
                }
                result["success"] = true;
                result["locked_count"] = static_cast<int>(utxos.size());
            }

            auto locked = mgr.getLockedUTXOs();
            din::Json locked_array = din::arr();
            for (const auto& outpoint : locked) {
                size_t colon_pos = outpoint.find(':');
                if (colon_pos != std::string::npos) {
                    din::Json utxo;
                    utxo["txid"] = outpoint.substr(0, colon_pos);
                    utxo["vout"] = std::stoi(outpoint.substr(colon_pos + 1));
                    locked_array.append(utxo);
                }
            }
            result["locked"] = locked_array;
            return result;
        }

        // Normal case: Lock/unlock specific UTXOs
        if (!has_outputs_param) {
            result["error"] = "Usage: wallet.lockunspent <unlock> <outputs_array>";
            return result;
        }

        for (Json::ArrayIndex i = 0; i < outputs_array.size(); ++i) {
            auto output = outputs_array[i];

            if (!output.isObject()) {
                result["error"] = "Invalid output format";
                return result;
            }

            if (!output["txid"].isString() || !output["vout"].isInt()) {
                result["error"] = "Each output must have 'txid' (string) and 'vout' (int)";
                return result;
            }

            std::string txid = output["txid"].as<std::string>();
            uint32_t vout = static_cast<uint32_t>(output["vout"].as<int>());

            if (unlock) {
                mgr.unlockUTXO(txid, vout);
            } else {
                mgr.lockUTXO(txid, vout);
            }
        }

        // Return currently locked UTXOs
        auto locked = mgr.getLockedUTXOs();
        din::Json locked_array = din::arr();
        for (const auto& outpoint : locked) {
            size_t colon_pos = outpoint.find(':');
            if (colon_pos != std::string::npos) {
                din::Json utxo;
                utxo["txid"] = outpoint.substr(0, colon_pos);
                utxo["vout"] = std::stoi(outpoint.substr(colon_pos + 1));
                locked_array.append(utxo);
            }
        }
        result["locked"] = locked_array;
        result["success"] = true;

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to lock/unlock UTXOs: ") + e.what();
        result["success"] = false;
    }

    return result;
}

/**
 * wallet.abandontransaction - Mark an unconfirmed transaction as abandoned (Phase 35.4)
 *
 * Returns inputs to spendable set, allowing replacement transactions.
 * Critical for recovering from stuck transactions.
 */
din::Json rpc_context_wallet_abandontransaction(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    if (!wallet_service->hasActiveWallet()) {
        result["error"] = "Wallet not loaded";
        return result;
    }

    if (params.empty() || !params[0].isString()) {
        result["error"] = "Usage: wallet.abandontransaction <txid>";
        return result;
    }

    try {
        if (RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result)) return result;
        auto& mgr = wallet_service->get();
        std::string txid = params[0].as<std::string>();

        // Get info before abandoning
        auto info = mgr.getAbandonmentInfo(txid);

        if (!info.success) {
            result["error"] = info.error;
            result["success"] = false;
            return result;
        }

        // Abandon the transaction
        bool abandoned = mgr.abandonTransaction(txid);

        if (abandoned) {
            result["success"] = true;
            result["abandoned"] = txid;
            result["inputs_returned"] = info.inputs_returned;
            result["amount_returned"] = info.amount_returned;
        } else {
            result["success"] = false;
            result["error"] = "Failed to abandon transaction";
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to abandon transaction: ") + e.what();
        result["success"] = false;
    }

    return result;
}

/**
 * wallet.getinfo - Get wallet information
 *
 * OLD: dinero::legacy::g_wallet_manager()->getCurrentWalletName()
 * NEW: ctx.daemon->wallet->getCurrentWalletName()
 */
din::Json rpc_context_wallet_getinfo(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    try {
        result["has_active_wallet"] = wallet_service->hasActiveWallet();

        if (wallet_service->hasActiveWallet()) {
            result["wallet_name"] = wallet_service->getCurrentWalletName();

            auto& mgr = wallet_service->get();
            result["encrypted"] = mgr.isWalletEncrypted();
            result["locked"] = mgr.isWalletLocked();
            result["hd_enabled"] = true;  // All Dinero wallets are HD (BIP86)
            result["unlocked"] = !mgr.isWalletLocked();
            result["account_index"] = 0;
            // The fingerprint is public wallet metadata, but deriving it uses
            // the in-memory HD seed. Only do so while the wallet is unlocked;
            // Qt will retain its last wallet-scoped identity while locked.
            if (!mgr.isWalletLocked()) {
                // The open wallet's own seed (not the process-wide HD state,
                // which gave every wallet the same value). Recorded in the
                // registry so the wallet list shows it while locked too.
                const std::string fingerprint = mgr.recordOpenWalletFingerprint();
                if (!fingerprint.empty()) result["fingerprint"] = fingerprint;
            }

            const bool mnemonic_backed = mgr.hasAuthoritativeBip39Mnemonic();
            const bool backup_acknowledged =
                mnemonic_backed && mgr.getSetting("bip39_backup_acknowledged") == "1";
            result["mnemonic_backup_available"] = mnemonic_backed;
            result["backup_acknowledged"] = backup_acknowledged;
            result["backup_required"] = !backup_acknowledged;
            result["recovery_status"] = !mnemonic_backed
                ? "legacy_raw_seed"
                : (backup_acknowledged ? "mnemonic_acknowledged" : "mnemonic_backup_required");
            if (!mnemonic_backed) {
                result["recovery_warning"] =
                    "No authoritative mnemonic exists for this wallet. Preserve the active wallet "
                    "database as the exact backup and migrate funds to a mnemonic-backed wallet.";
            }

            const auto balance = ReadWithCurrentLegacyTransparentTip(ctx, wallet_service,
                [](dinero::WalletManager& wallet, const std::string&) {
                    return wallet.getBalance();
                });
            if (ReadLegacyTransparentScope(wallet_service, result["wallet_name"].asString()) ==
                dinero::WalletManager::LegacyTransparentState::Complete)
                MarkLegacyTransparentLimitedScope(result);
            result["balance"] = balance.total;
            result["utxo_count"] = balance.utxo_count;

            // Primary transparent address
            try {
                auto addrs = mgr.listAddresses(false);
                if (!addrs.empty())
                    result["primary_address"] = addrs[0].address;
            } catch (...) {}

        } else {
            result["hd_enabled"] = false;
            result["unlocked"] = false;
        }

        auto wallets = wallet_service->listWallets();
        din::Json wallet_array = din::arr();
        for (const auto& w : wallets) {
            wallet_array.append(w);
        }
        result["available_wallets"] = wallet_array;

        if (wallet_service->hasActiveWallet() &&
            RefuseAfterLegacyTransparentRead(ctx, wallet_service, result)) return result;
        result["rpc_schema"] = "din.wallet.v1";
    } catch (const LegacyBalanceNotCurrent& e) {
        din::Json refusal;
        MarkLegacyBalanceNotCurrent(refusal, e);
        if (result.isMember("wallet_name")) refusal["wallet_name"] = result["wallet_name"];
        result = std::move(refusal);
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to get wallet info: ") + e.what();
    }

    return result;
}

/**
 * wallet.validateaddress - Validate Dinero address format
 */
din::Json rpc_context_wallet_validateaddress(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.validateaddress <address>";
        return result;
    }

    std::string address = params[0].as<std::string>();

    // Proper bech32/bech32m decode for the active network. Handles SegWit v0
    // (P2WPKH/P2WSH) and v1 Taproot (BIP350/bech32m), populating scriptPubKey.
    const std::string& hrp = dinero::HrpForActiveNetworkRef();
    dinero::WitnessAddressInfo info = dinero::DecodeWitnessAddress(address, hrp);

    result["isvalid"] = info.is_valid;
    result["address"] = address;
    result["ismine"] = false;

    if (info.is_valid) {
        auto to_hex = [](const std::vector<uint8_t>& v) {
            std::string out;
            out.reserve(v.size() * 2);
            static constexpr char kHex[] = "0123456789abcdef";
            for (uint8_t b : v) { out.push_back(kHex[(b >> 4) & 0xF]); out.push_back(kHex[b & 0xF]); }
            return out;
        };
        result["iswitness"] = info.is_witness;
        result["isscript"] = (info.witness_version == 0 && info.witness_program.size() == 32);
        result["witness_version"] = info.witness_version;
        result["witness_program"] = to_hex(info.witness_program);
        // For taproot this is 5120<32-byte program>.
        result["scriptPubKey"] = to_hex(info.script_pubkey);
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (wallet_service && wallet_service->hasActiveWallet()) {
        try {
            result["ismine"] = wallet_service->get().isAddressMine(address);
        } catch (...) {
            result["ismine"] = false;
        }
    }

    return result;
}

/**
 * wallet.lock - Lock encrypted wallet
 */
din::Json rpc_context_wallet_lock(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        wallet_service->get().lockWallet();
        result["success"] = true;
        if (ctx.logger) {
            ctx.logger->info("[wallet.lock] Wallet locked");
        }
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to lock wallet: ") + e.what();
        if (ctx.logger) {
            ctx.logger->error("[wallet.lock] Failed: " + std::string(e.what()));
        }
    }

    return result;
}

/**
 * wallet.unlock - Unlock encrypted wallet
 */
din::Json rpc_context_wallet_unlock(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.unlock <password> [timeout_seconds]";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        auto wallet_use = dinero::WalletService::AcquireWalletUse(wallet_service);
        std::string passphrase = params[0].as<std::string>();
        int timeout = 0;
        if (params.size() >= 2 && params[1].is<int>()) {
            timeout = params[1].as<int>();
        }

        uint64_t unlocked_session = 0;
        {
            // Pin the selected wallet only for the actual unlock transaction.
            // Release this lease before canonical source capture and replay.
            auto lease = wallet_use->Wallet().AcquireDatabaseLease();
            unlocked_session = lease->Session();
            wallet_use->Wallet().unlockWallet(passphrase, timeout);
        }
        result["success"] = true;
        const auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (source && source->HasFullArchiveWalletIndexV3()) {
            // Unlock only makes the keys available. The owner-scoped runtime
            // worker certifies v3 recovery separately; the legacy snapshot
            // hook always refuses v3 and its warning is not recovery status.
            result["recovery_mode"] = "owner_scoped_async";
        } else if (wallet_use->Wallet().AcquireDatabaseLease()->LegacyV3UpgradeRequired()) {
            // Never run the full-archive v2 origin replay inline on this RPC;
            // that class migrates only through the offline v3 upgrade.
            result["recovery_mode"] = "upgrade_required";
            result["recovery_warning"] = dinero::WalletManager::kLegacyWalletV3UpgradeRequired;
        } else if (wallet_use->Wallet().AcquireDatabaseLease()->SecondWalletOnSnapshotNode()) {
            result["recovery_mode"] = "requires_full_archive";
            result["recovery_warning"] = dinero::WalletManager::kSecondWalletOnSnapshotNode;
        } else {
            std::string recovery_error;
            if (!wallet_service->RecoverActiveWalletFromSnapshotIfNeeded(&recovery_error, unlocked_session)) {
                result["recovery_warning"] = recovery_error;
            }
        }
        if (ctx.logger) {
            ctx.logger->info("[wallet.unlock] Wallet unlocked");
        }
    } catch (const std::exception& e) {
        std::string error_text = e.what();
        if (error_text == "Invalid passphrase") {
            error_text = "Invalid password";
        } else if (error_text == "Passphrase cannot be empty") {
            error_text = "Password cannot be empty";
        }
        result["error"] = std::string("Failed to unlock wallet: ") + error_text;
        if (ctx.logger) {
            ctx.logger->error("[wallet.unlock] Failed: " + std::string(e.what()));
        }
    }

    return result;
}

/**
 * wallet.encrypt - Encrypt wallet with passphrase
 */
din::Json rpc_context_wallet_encrypt(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.encrypt <passphrase>";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        std::string passphrase = params[0].as<std::string>();
        wallet_service->get().encryptWallet(passphrase);
        result["success"] = true;
        result["message"] = "Wallet encrypted successfully. Please backup your wallet.";
        if (ctx.logger) {
            ctx.logger->info("[wallet.encrypt] Wallet encrypted");
        }
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to encrypt wallet: ") + e.what();
        if (ctx.logger) {
            ctx.logger->error("[wallet.encrypt] Failed: " + std::string(e.what()));
        }
    }

    return result;
}

/**
 * wallet.passphrasechange - Change wallet passphrase
 */
din::Json rpc_context_wallet_passphrasechange(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.size() < 2 || !params[0].is<std::string>() || !params[1].is<std::string>()) {
        result["error"] = "Usage: wallet.passphrasechange <old_passphrase> <new_passphrase>";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        std::string old_pass = params[0].as<std::string>();
        std::string new_pass = params[1].as<std::string>();
        wallet_service->get().changePassphrase(old_pass, new_pass);
        result["success"] = true;
        if (ctx.logger) {
            ctx.logger->info("[wallet.passphrasechange] Wallet passphrase changed");
        }
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to change passphrase: ") + e.what();
        if (ctx.logger) {
            ctx.logger->error("[wallet.passphrasechange] Failed: " + std::string(e.what()));
        }
    }

    return result;
}

/**
 * wallet.sendtoaddress - Send DIN to address
 *
 * Phase 33.4: Full transaction creation, signing, and broadcast
 */
din::Json rpc_context_wallet_sendtoaddress(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;
    if (RefuseIfSafeMode(ctx, result)) return result;  // spec Fatal §3

    const auto log_info = [&ctx](const std::string& msg) {
        if (ctx.logger) {
            ctx.logger->info(msg);
        } else {
            dinero::g_logger.info(msg);
        }
    };
    const auto log_debug = [&ctx](const std::string& msg) {
        if (ctx.logger) {
            ctx.logger->debug(msg);
        } else {
            dinero::g_logger.debug(msg);
        }
    };
    const auto log_error = [&ctx](const std::string& msg) {
        if (ctx.logger) {
            ctx.logger->error(msg);
        } else {
            dinero::g_logger.error(msg);
        }
    };

    if ((!params.isObject() && params.size() < 2) ||
        (params.isObject() && params.empty())) {
        result["error"] = "Usage: wallet.sendtoaddress <address> <amount> [fee_rate] [comment], or {address, amount_una}";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    // A completed full-archive v3 recovery has an independently verified
    // transparent coin inventory. Only this ordinary send path can use it;
    // other wallet mutation RPCs retain the Orchard-enrollment refusal.
    // #939: a native-complete wallet uses the same receipt-fenced payment
    // owner; its change comes from the pooled chain. Orchard owners are
    // authenticated before claiming send readiness or signing.
    bool recovered_v3_send = false;
    bool native_v3_send = false;
#if DINERO_WALLET_RAW_ORCHARD
    if (ctx.daemon->chainstate) {
        auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (source && source->HasFullArchiveWalletIndexV3()) {
            auto use = dinero::WalletService::AcquireWalletUse(wallet_service);
            auto lease = use->Wallet().AcquireDatabaseLease();
            recovered_v3_send = lease->TypedTransparentState() ==
                dinero::WalletManager::LegacyTransparentState::Complete;
            native_v3_send = recovered_v3_send &&
                lease->NativeV3TransparentState() == dinero::WalletManager::NativeV3State::Complete;
        }
    }
#endif
    if (recovered_v3_send) {
        if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) return result;
        auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (!source || !source->RecoveredV3TransparentSendSourceReady()) {
            result["error"] = "Recovered payment selected source unavailable";
            result["error_code"] = "wallet_v3_send_source_unavailable";
            return result;
        }
    } else if (RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result)) {
        return result;
    }

    // Check if wallet is locked
    if (wallet_service->get().isWalletLocked()) {
        result["error"] = "Wallet is locked. Use wallet.unlock first.";
        return result;
    }
#if DINERO_WALLET_RAW_ORCHARD
    if (native_v3_send && !rpc_context_native_v3_ordinary_inventory_ready(
            ctx,wallet_service->get().getCurrentWalletName())) {
        result["error"] = dinero::WalletManager::kNativeWalletSendUnavailableOnV3;
        result["error_code"] = "wallet_native_send_unavailable_on_v3";
        result["retryable"] = false;
        return result;
    }
#endif
    // Check chainstate for UTXOs
    if (!ctx.daemon->chainstate) {
        result["error"] = "Chainstate service not available";
        return result;
    }

    auto chainstate_service = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
    if (!chainstate_service || !chainstate_service->utxoIndex()) {
        result["error"] = "UTXO index not available";
        return result;
    }

    try {
        const auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet_service);
        const auto source_use=dinero::ChainstateService::AcquireWalletIndexUse(chainstate_service);
        const auto signing_identity=dinero::CaptureWalletSigningIdentity(wallet_use->Wallet(),ctx.walletName);
        // Support both array and object parameter formats
        // Array: [address, amount, fee_rate, comment, broadcast]
        // Object: {"address": "...", "amount": 1.0, "preview": true} for dry-run
        std::string address;
        double amount_din = 0.0;
        uint64_t parsed_amount_una = 0;
        std::string amount_error;
        double fee_rate = 0.0;  // Will auto-estimate if not provided
        bool fee_auto_estimated = false;
        bool broadcast = true;  // Default: sign and broadcast (production behavior)
        bool allow_unconfirmed_chain = false;  // Opt-in only for chain-building experiments
        std::string override_change_address;  // Phase 6: client-specified change address

        if (params.isObject()) {
            // Object format (named parameters)
            if (!params.isMember("address") || !params["address"].isString()) {
                result["error"] = "Missing or invalid 'address' parameter";
                return result;
            }
            const bool has_amount = params.isMember("amount");
            const bool has_amount_una = params.isMember("amount_una");
            if (has_amount == has_amount_una) {
                result["error"] = "Provide exactly one of 'amount' (DIN) or 'amount_una' (integer una)";
                return result;
            }
            address = params["address"].asString();
            const bool amount_ok = has_amount_una
                ? dinero::rpc::ParseUnaAmount(params["amount_una"], parsed_amount_una, amount_error)
                : dinero::rpc::ParseDinAmountToUna(params["amount"], parsed_amount_una, amount_error);
            if (!amount_ok) {
                result["error"] = "Invalid amount: " + amount_error;
                return result;
            }

            if (params.isMember("fee_rate") && params["fee_rate"].isNumeric()) {
                fee_rate = params["fee_rate"].asDouble();
            }
            if (params.isMember("preview") && params["preview"].isBool()) {
                broadcast = !params["preview"].asBool();
            } else if (params.isMember("test_mode") && params["test_mode"].isBool()) {
                broadcast = params["test_mode"].asBool();  // backward compat
            }
            if (params.isMember("allow_unconfirmed_chain") && params["allow_unconfirmed_chain"].isBool()) {
                allow_unconfirmed_chain = params["allow_unconfirmed_chain"].asBool();
            }
            // Phase 6: Optional client-specified change address
            if (params.isMember("change_address") && params["change_address"].isString()) {
                override_change_address = params["change_address"].asString();
            }
        } else if (params.isArray() && params.size() >= 2) {
            // Array format (positional parameters)
            address = params[0].asString();
            if (!dinero::rpc::ParseDinAmountToUna(params[1], parsed_amount_una, amount_error)) {
                result["error"] = "Invalid amount: " + amount_error;
                return result;
            }

            if (params.size() >= 3 && params[2].isNumeric()) {
                fee_rate = params[2].asDouble();
            }
            // Skip params[3] (comment) - not used
            if (params.size() >= 5 && params[4].isBool()) {
                broadcast = params[4].asBool();  // positional backward compat
            }
            if (params.size() >= 6 && params[5].isBool()) {
                allow_unconfirmed_chain = params[5].asBool();
            }
        } else {
            result["error"] = "Invalid parameters. Use array [address, amount, ...] or object {address, amount, ...}";
            return result;
        }

        // Phase 34a: Apply stored wallet.txfee_din_kb setting if no explicit fee_rate given
        if (fee_rate <= 0.0) {
            std::string stored_fee = wallet_service->get().getSetting("wallet.txfee_din_kb");
            if (!stored_fee.empty()) {
                try {
                    double din_kb = std::stod(stored_fee);
                    if (din_kb > 0.0) {
                        // Convert DIN/KB → una/byte (matches mempool lane-weight units)
                        // 1 DIN/KB = 1e8 una / 1000 bytes = 1e5 una/byte
                        fee_rate = din_kb * 1e8 / 1000.0;
                    }
                } catch (const std::exception& e) {
                    log_debug("[wallet.sendtoaddress] wallet.txfee_din_kb parse error: " + std::string(e.what()));
                }
            }
        }

        // Phase 34b: Auto-estimate fee from mempool if not provided
        if (fee_rate <= 0.0 && ctx.daemon->mempool) {
            auto mempool_service = std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool);
            if (mempool_service) {
                auto fee_estimator = mempool_service->getFeeEstimator();
                if (fee_estimator) {
                    // Use NORMAL target (6 blocks)
                    auto estimate = fee_estimator->estimateFee(dinero::policy::FeeTarget::NORMAL);
                    if (estimate.is_sufficient_data && estimate.fee_rate > 0) {
                        fee_rate = static_cast<double>(estimate.fee_rate) / 1000.0;  // Convert una/kB to una/vB
                        fee_auto_estimated = true;
                        log_debug("[wallet.sendtoaddress] Auto-estimated fee: " +
                                  std::to_string(fee_rate) + " una/vB (confidence: " +
                                  std::to_string(estimate.confidence * 100) + "%)");
                    }
                }

                // Fallback: use mempool average
                if (fee_rate <= 0.0) {
                    auto stats = mempool_service->mempool().getStats();
                    if (stats.avg_fee_rate > 0) {
                        fee_rate = stats.avg_fee_rate;
                        fee_auto_estimated = true;
                    }
                }
            }
        }

        // Final fallback: minimum relay fee (1.0 una/byte, matching mempool lane-weight check)
        if (fee_rate <= 0.0) {
            fee_rate = 1.0;  // 1 una/byte minimum
        }

        // Coin selection and the signer use an integer una/vbyte rate. A
        // positive fractional estimate previously truncated to zero, making a
        // normal send fail with "Fee is zero". Round up once for every caller.
        const double max_safe_rate = static_cast<double>(
            std::numeric_limits<uint64_t>::max() / dinero::consensus::MAX_BLOCK_WEIGHT);
        if (!std::isfinite(fee_rate) || fee_rate > max_safe_rate) {
            result["error"] = "Invalid fee rate: outside safe transaction fee range";
            return result;
        }
        fee_rate = std::ceil(std::max(1.0, fee_rate));

        amount_din = dinero::rpc::UnaToDin(parsed_amount_una);

        if (!broadcast) {
            log_info("[wallet.sendtoaddress] Preview mode (preview=true)");
        }

        // The RPC boundary already resolved the value to one exact una amount.
        const int64_t amount_una = static_cast<int64_t>(parsed_amount_una);

        // Get active network HRP
        const std::string& hrp = dinero::HrpForActiveNetworkRef();

        // Validate address format. DecodeAddressAuto handles P2WPKH, P2WSH,
        // P2TR. DecodeP2MRAddress handles witness v3 (BIP-360). Try both.
        {
            bool addr_ok = false;
            try {
                auto parsed = dinero::DecodeAddressAuto(address);
                addr_ok = dinero::IsValidDestination(parsed.dest);
            } catch (...) {}
            if (!addr_ok) {
                addr_ok = dinero::wallet::DecodeP2MRAddress(address).has_value();
            }
            if (!addr_ok) {
                const auto text = address.substr(0, address.find('1'));
                const bool private_address = text == "dinorch" || text == "tdinorch" || text == "rdinorch" ||
                    text == "dinsh" || text == "tdinsh" || text == "rdinsh";
                result["error"] = private_address ? "This is a private address. Pay it from the Shielded page."
                                                  : "Invalid address: unsupported format";
                return result;
            }
        }

        log_info("[wallet.sendtoaddress] Preparing transaction to " + address +
                 " for " + std::to_string(amount_din) + " DIN");

        // Wait for the wallet worker to process blocks up to the chain tip.
        // The worker runs asynchronously — without this gate, a UTXO mined
        // in the latest block may not be in the wallet's utxos table yet,
        // causing "insufficient funds" or stale balances. The 5-second
        // timeout is generous; regtest blocks process in <1 ms each.
        if (ctx.daemon->chainstate) {
            auto cs = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
            if (cs) {
                const uint32_t chain_tip = cs->getBlockHeight();
                wallet_service->get().WaitForHeight(chain_tip, std::chrono::milliseconds(5000));
            }
        }
        if (broadcast && !recovered_v3_send &&
            RefuseWhilePrivateAccountsAreBehind(wallet_use->Wallet(), *chainstate_service, kPrivateAccountsWait, result))
            return result;

        // Get wallet UTXOs
        auto utxos = wallet_service->get().listUnspentUTXOs(1, 9999999);
        if (utxos.empty()) {
            result["error"] = "No confirmed UTXOs available";
            return result;
        }

        size_t mempool_spent_filtered = 0;
        size_t locked_filtered = 0;
        size_t live_forest_filtered = 0;

        // STEP 3: Filter out mempool-spent UTXOs (fix wallet infrastructure for honest policy testing)
        // Without this filter, wallet reuses UTXOs that are already spent in mempool
        auto mempool_service = std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool);
        if (mempool_service) {
            const auto& mempool = mempool_service->mempool();

            // Remove spent UTXOs
            utxos.erase(
                std::remove_if(utxos.begin(), utxos.end(),
                    [&mempool, &mempool_spent_filtered](const dinero::WalletManager::WalletUTXO& utxo) {  // Phase M.3: WalletUTXO
                        // Check if this UTXO is spent in mempool (Phase M.4: OutPoint takes TxId)
                        OutPoint outpoint(dinero::TxId(uint256::FromHexUnsafe(utxo.txid)), utxo.vout);
                        const bool spent_in_mempool = mempool.isOutputSpentInMempool(outpoint);
                        if (spent_in_mempool) {
                            ++mempool_spent_filtered;
                        }
                        return spent_in_mempool;
                    }),
                utxos.end()
            );

            // Phase 35.3: Remove locked UTXOs from selection
            const auto reserved = utxos.empty() ? std::set<std::string>{} : ReservedCoins(wallet_service->get());
            utxos.erase(
                std::remove_if(utxos.begin(), utxos.end(),
                    [&locked_filtered, &reserved](const dinero::WalletManager::WalletUTXO& utxo) {  // Phase M.3: WalletUTXO
                        const bool locked = reserved.contains(utxo.txid + ":" + std::to_string(utxo.vout));
                        if (locked) {
                            ++locked_filtered;
                        }
                        return locked;
                    }),
                utxos.end()
            );

            // STEP 3.2: Optionally add mempool-created UTXOs for explicit
            // chain-building experiments. Real sends should default to confirmed
            // chain-backed inputs so a live unconfirmed tx graph cannot silently
            // absorb fresh payments.
            if (broadcast && allow_unconfirmed_chain) {
                // Phase M.0: Get txids directly as uint256 (never string→uint256 conversion)
                auto mempool_txids = mempool.getTransactionIds();
                size_t added_outputs = 0;
                std::unordered_map<std::string, std::string> script_to_path;

                // Build scriptPubKey -> BIP32 path lookup from wallet metadata.
                for (const auto& row : wallet_service->get().listAddresses(false)) {
                    if (row.script_pubkey.empty()) continue;

                    int purpose = 86;  // Taproot default
                    if (row.type == "p2wpkh" || row.type == "legacy") {
                        purpose = 84;
                    }

                    std::string path = BuildStandardDerivationPath(
                        static_cast<uint32_t>(purpose),
                        row.account,
                        row.change,
                        row.index);
                    script_to_path[row.script_pubkey] = path;
                }

                for (const auto& txid : mempool_txids) {
                    // Phase M.0: Get transaction using uint256 txid
                    auto tx_ptr = mempool.getTransaction(txid);
                    if (!tx_ptr) continue;
                    const auto& tx = *tx_ptr;

                    for (size_t vout = 0; vout < tx.vout.size(); ++vout) {
                        // Phase M.4: OutPoint takes TxId, not uint256
                        OutPoint outpoint(dinero::TxId(txid), static_cast<uint32_t>(vout));
                        if (mempool.isOutputSpentInMempool(outpoint)) {
                            continue;
                        }

                        // Only include mempool outputs we can sign:
                        // enforce script ownership and carry script identity forward.
                        const auto& txout = tx.vout[vout];
                        std::string script_pubkey_hex = dinero::TransactionSerializer::ToHex(txout.scriptPubKey);
                        if (script_pubkey_hex.empty() || !wallet_service->get().isScriptMine(script_pubkey_hex)) {
                            continue;
                        }
                        auto path_it = script_to_path.find(script_pubkey_hex);
                        if (path_it == script_to_path.end()) {
                            if (ctx.logger) {
                                ctx.logger->debug("[TEST_ONLY] Skipping mempool UTXO without known path: " +
                                                txid.GetHex().substr(0, 16) + ":" + std::to_string(vout));
                            }
                            continue;
                        }

                        dinero::WalletManager::WalletUTXO utxo;  // Phase M.3: WalletUTXO
                        utxo.txid = txid.GetHex();  // Convert to string ONLY at wallet boundary
                        utxo.vout = static_cast<uint32_t>(vout);
                        utxo.amount_una = txout.value.GetUna();  // Phase M.6.2
                        utxo.amount_din = static_cast<double>(utxo.amount_una) / 1e8;
                        utxo.spendable = true;
                        utxo.is_mature = true;  // Mempool outputs immediately spendable
                        utxo.confirmations = 0; // Unconfirmed
                        utxo.is_coinbase = false;
                        utxo.is_spent = false;
                        utxo.height = 0;
                        utxo.address = "";
                        utxo.script_pubkey = script_pubkey_hex;
                        utxo.derivation_path = path_it->second;
                        utxo.is_confidential = txout.is_confidential;
                        utxo.label = "mempool";

                        utxos.push_back(utxo);
                        ++added_outputs;
                    }
                }

                if (ctx.logger) {
                    ctx.logger->debug("[TEST_ONLY] Added " + std::to_string(added_outputs) +
                                    " signable mempool outputs to UTXO set for chain building");
                }
            } else if (ctx.logger && broadcast) {
                ctx.logger->debug("[wallet.sendtoaddress] Using confirmed chain-backed UTXOs only");
            }
        }

        utxos.erase(
            std::remove_if(utxos.begin(), utxos.end(),
                [&](const dinero::WalletManager::WalletUTXO& utxo) {
                    if (!utxo.spendable || !utxo.is_mature || utxo.is_confidential) {
                        return false;
                    }

                    std::string forest_reason;
                    if (WalletUtxoIsPresentInLiveUtreexoForest(utxo, chainstate_service, &forest_reason)) {
                        return false;
                    }

                    ++live_forest_filtered;
                    log_debug("[wallet.sendtoaddress] Skipping UTXO absent from live Utreexo forest: " +
                              utxo.txid.substr(0, 16) + ":" + std::to_string(utxo.vout) +
                              " (" + forest_reason + ")");
                    return true;
                }),
            utxos.end()
        );

        if (utxos.empty()) {
            std::ostringstream error;
            error << "No available transparent mature UTXOs after filtering";
            if (live_forest_filtered > 0 || mempool_spent_filtered > 0 || locked_filtered > 0) {
                error << " (missing_from_live_forest=" << live_forest_filtered
                      << ", spent_in_mempool=" << mempool_spent_filtered
                      << ", locked=" << locked_filtered << ")";
            }
            result["error"] = error.str();
            return result;
        }

        // Calculate total available balance for the active transparent wallet surface.
        int64_t total_available = 0;
        for (const auto& utxo : utxos) {
            if (utxo.spendable && utxo.is_mature && !utxo.is_confidential) {
                total_available += static_cast<int64_t>(utxo.amount_una);
            }
        }

        if (total_available < amount_una) {
            result["error"] = "Insufficient funds. Available: " +
                            std::to_string(static_cast<double>(total_available) / 1e8) + " DIN";
            return result;
        }

        // Phase M.3: RPC boundary - convert WalletManager RPC type to wallet canonical type
        std::vector<dinero::CanonicalWalletUTXO> available_utxos;
        for (const auto& utxo : utxos) {
            if (!utxo.spendable || !utxo.is_mature) continue;
            // Retired legacy private-lane outputs are not spendable through the
            // active transparent wallet flow.
            if (utxo.is_confidential) continue;
            if (utxo.derivation_path.empty()) {
                log_debug("[wallet.sendtoaddress] Skipping UTXO without derivation path: " +
                          utxo.txid.substr(0, 16) + ":" + std::to_string(utxo.vout));
                continue;
            }

            dinero::CanonicalWalletUTXO converted;
            converted.txid = dinero::uint256::FromHexUnsafe(utxo.txid);
            converted.vout = utxo.vout;
            converted.value = dinero::AmountUna::Una(utxo.amount_una);  // Phase M.6.2
            converted.path = utxo.derivation_path;  // BIP32 path for key derivation
            converted.height = utxo.height;
            converted.is_coinbase = utxo.is_coinbase;

            // Convert hex script_pubkey to binary spk
            if (!utxo.script_pubkey.empty()) {
                std::string hex = utxo.script_pubkey;
                converted.spk.reserve(hex.size() / 2);
                for (size_t i = 0; i < hex.size(); i += 2) {
                    uint8_t byte = static_cast<uint8_t>(
                        std::stoi(hex.substr(i, 2), nullptr, 16)
                    );
                    converted.spk.push_back(byte);
                }
            }

            available_utxos.push_back(converted);
        }

        if (available_utxos.empty()) {
            result["error"] = "No spendable UTXOs available";
            return result;
        }

        // Phase M.3: CoinSelector now uses CanonicalWalletUTXO directly (no conversion needed)
        // Use frozen CoinSelector engine (BnB + privacy heuristics)
        // num_outputs = 2 (payment + potential change) matches current inline behavior
        auto coin_result = dinero::CoinSelector::SelectCoins(
            available_utxos,
            static_cast<uint64_t>(amount_una),
            static_cast<uint64_t>(fee_rate),
            2  // num_outputs: payment + potential change (matches inline code: 31 * 2)
        );

        if (!coin_result.success) {
            result["error"] = coin_result.error;
            return result;
        }

        // Convert selected coins back to WalletManager::WalletUTXO format
        std::vector<dinero::WalletManager::WalletUTXO> selected_utxos;
        for (const auto& coin : coin_result.selected_coins) {
            const auto coin_txid = coin.txid.GetHex();  // Phase M.3: uint256.GetHex()
            // Find original UTXO from WalletManager format
            for (const auto& orig_utxo : utxos) {
                if (orig_utxo.txid == coin_txid &&
                    orig_utxo.vout == coin.vout) {
                    selected_utxos.push_back(orig_utxo);
                    break;
                }
            }
        }

        int64_t selected_total = coin_result.total_value;
        int64_t estimated_fee = coin_result.fee;
        int64_t change_amount = coin_result.change_amount;

        // The v3 recovery owns only the scripts already proved by its two
        // receipts. Deriving a new script would invalidate those receipts;
        // using the recipient for change could lose the remainder of a coin.
        // Reuse an existing input address only after matching its recorded
        // script and signing key. The payment owner checks it again at commit.
        std::string change_address;
        if (recovered_v3_send) {
            if (!override_change_address.empty()) {
                result["error"] = "Recovered transparent wallet cannot override its change address";
                result["error_code"] = "wallet_v3_change_override_unavailable";
                return result;
            }
            auto lease = wallet_use->Wallet().AcquireDatabaseLease();
            if (lease->Session() != signing_identity.session ||
                lease->WalletName() != signing_identity.name)
                throw std::runtime_error("Recovered payment wallet selection changed");
            auto pin = lease->CopyRecoverySeed(signing_identity.session);
            if (native_v3_send) {
                // First pooled change-chain address with no coin history. It
                // was sealed by the enrollment receipts; nothing is derived.
                change_address = lease->NativeV3PooledChangeAddress(*pin);
            }
            // A wallet enrolled before the change pool existed (and the legacy
            // class) reuses an owned input address instead.
            for (const auto& coin : selected_utxos) {
                if (!change_address.empty()) break;
                if (coin.address.empty() || coin.script_pubkey.empty()) continue;
                auto recorded = wallet_use->Wallet().getScriptPubKeyForAddress(coin.address);
                if (!recorded || *recorded != coin.script_pubkey) continue;
                auto key = lease->ResolveSigningKey(coin.script_pubkey, *pin);
                if (key && key->secret.size() == 32) {
                    change_address = coin.address;
                    break;
                }
            }
            if (change_address.empty()) {
                result["error"] = "Recovered transparent wallet has no existing owned change address";
                result["error_code"] = "wallet_v3_change_owner_unavailable";
                return result;
            }
        } else if (!override_change_address.empty()) {
            change_address = override_change_address;
            if (ctx.logger) {
                ctx.logger->debug("[wallet.sendtoaddress] Using client-specified change address: " + change_address.substr(0, 20) + "...");
            }
        } else {
            if (broadcast && RefuseWhilePrivateAccountsAreBehind(wallet_use->Wallet(), *chainstate_service, {}, result))
                return result;
            change_address = wallet_service->get().getNewAddress("change", "taproot");
        }
        if (!recovered_v3_send && change_address.empty()) {
            // Fallback: use recipient address for change
            change_address = address;
            if (ctx.logger) {
                ctx.logger->debug("[wallet.sendtoaddress] Using recipient address for change (no change address derived)");
            }
        }

        // Preview reports actual resolvable ordinary keys without retaining
        // secret hex. Signing independently rechecks this captured session.
        size_t available_keys=0;
        if(!broadcast) {
            auto lease=wallet_service->get().AcquireDatabaseLease();
            if(lease->Session()!=signing_identity.session || lease->WalletName()!=signing_identity.name)
                throw std::runtime_error("Selected wallet signing session changed");
            auto pin=lease->CopyRecoverySeed(signing_identity.session);
            for(const auto& coin:selected_utxos) {
                auto script=coin.script_pubkey;
                if(script.empty() && !coin.address.empty()) {
                    auto recorded=wallet_service->get().getScriptPubKeyForAddress(coin.address);
                    if(recorded)script=*recorded;
                }
                auto key=lease->ResolveSigningKey(script,*pin);
                if(key && !key->secret.empty())++available_keys;
            }
        }

        // ========================================================================
        // Broadcast mode: Build, sign, and submit transaction
        // ========================================================================
        if (broadcast) {
            // Phase M.3: RPC boundary - convert to canonical wallet UTXO
            std::vector<dinero::CanonicalWalletUTXO> utxos_for_builder;
            for (const auto& utxo : selected_utxos) {
                dinero::CanonicalWalletUTXO converted;
                converted.txid = dinero::uint256::FromHexUnsafe(utxo.txid);
                converted.vout = utxo.vout;
                converted.value = dinero::AmountUna::Una(utxo.amount_una);  // Phase M.6.2
                converted.path = utxo.derivation_path;  // BIP32 path for key derivation
                converted.height = utxo.height;
                converted.is_coinbase = utxo.is_coinbase;

                // Convert hex script_pubkey to binary spk
                if (!utxo.script_pubkey.empty()) {
                    std::string hex = utxo.script_pubkey;
                    converted.spk.reserve(hex.size() / 2);
                    for (size_t i = 0; i < hex.size(); i += 2) {
                        uint8_t byte = static_cast<uint8_t>(
                            std::stoi(hex.substr(i, 2), nullptr, 16)
                        );
                        converted.spk.push_back(byte);
                    }
                }

                utxos_for_builder.push_back(converted);
            }

            // Step 1: Build unsigned transaction using UnsignedTxBuilder
            dinero::BuildOptions build_opts;
            build_opts.fee_rate = static_cast<uint64_t>(fee_rate);
            build_opts.enable_rbf = true;
            build_opts.change_address = change_address;

            std::vector<dinero::TxOutputRequest> outputs;
            outputs.push_back(dinero::TxOutputRequest(address, amount_una));

            auto build_result = dinero::UnsignedTxBuilder::Build(utxos_for_builder, outputs, build_opts);
            if (!build_result.success) {
                result["error"] = "Failed to build transaction: " + build_result.error;
                return result;
            }

            if (recovered_v3_send) {
                if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) return result;
            } else if (RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result)) {
                return result;
            }
            // A stored payment keeps its coins reserved until it is mined. So ask
            // first whether the node takes it: a refused one is not stored.
            if (!ctx.daemon->mempool) {
                result["error"] = "Mempool service not available";
                return result;
            }
            auto mempool_service = std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool);
            if (!mempool_service) {
                result["error"] = "Mempool service unavailable";
                return result;
            }
            {
                const auto preview = dinero::SignWalletTransaction(
                    wallet_service->get(), signing_identity, build_result.unsigned_tx);
                if (!preview.success) {
                    result["error"] = "Failed to sign transaction: " + preview.error;
                    return result;
                }
                const auto preflight = mempool_service->Test(preview.signed_tx.tx, dinero::TxOrigin::WALLET);
                if (!preflight) {
                    result["error"] = "Transaction preflight unavailable";
                    return result;
                }
                if (preflight->rejected()) {
                    result["error"] = "Nothing was sent: " + preflight->message;
                    result["reject_code"] = TxRejectCodeToString(preflight->code);
                    result["reject_reason"] = preflight->message;
                    return result;
                }
            }
            auto sign_result=chainstate_service->signAndStageWalletPayment(
                wallet_use->Wallet(),signing_identity,build_result.unsigned_tx,
                dinero::PendingPaymentIntent{address,parsed_amount_una,""});

            if (!sign_result.success) {
                result["error"] = "Failed to sign transaction: " + sign_result.error;
                return result;
            }

            result["txid"] = sign_result.signed_tx.tx.GetTxid().AsUint256().GetHex();
            result["payment_retained"] = true;
            // Step 3: Submit to mempool
            const dinero::Transaction& signed_tx = sign_result.signed_tx.tx;

            if (ctx.logger) {
                ctx.logger->info("[wallet.sendtoaddress] Submitting signed TX: " + signed_tx.GetTxid().AsUint256().GetHex().substr(0, 16) + "...");
            }

            // Submit to mempool WITH relay (broadcast to network)
            auto submit_result = mempool_service->mempool().submitTransaction(signed_tx, "rpc:wallet.sendtoaddress", true);

            result["status"] = "signed_and_submitted";
            result["accepted"] = submit_result.accepted();
            if (submit_result.rejected()) {
                result["reject_code"] = TxRejectCodeToString(submit_result.code);
                result["reject_reason"] = submit_result.message;
            }
            std::string sent_txid = signed_tx.GetTxid().AsUint256().GetHex();
            double fee_din = static_cast<double>(sign_result.signed_tx.fee) / 1e8;

            result["txid"] = sent_txid;
            result["amount"] = amount_din;
            result["amount_una"] = static_cast<din::Json::UInt64>(parsed_amount_una);
            result["estimated_fee"] = fee_din;
            result["fee_rate"] = fee_rate;
            result["inputs"] = static_cast<int>(selected_utxos.size());
            result["outputs"] = static_cast<int>(signed_tx.vout.size());

            // Phase 6: Enhanced response for client-side tracking
            result["change_address"] = change_address;
            result["change_amount_una"] = static_cast<int64_t>(change_amount);
            result["fee_paid_una"] = static_cast<int64_t>(sign_result.signed_tx.fee);
            {
                din::Json inputs_arr = din::arr();
                for (const auto& utxo : selected_utxos) {
                    din::Json inp;
                    inp["txid"] = utxo.txid;
                    inp["vout"] = static_cast<int>(utxo.vout);
                    inp["amount_una"] = static_cast<int64_t>(utxo.amount_una);
                    inputs_arr.append(inp);
                }
                result["selected_inputs"] = inputs_arr;
            }

            // The signed body, explicit intent, history and reservations were
            // committed before submit. Rejection/exception is not proof that
            // publication did not happen, so this owner remains recoverable.
            result["payment_retained"] = true;

            if (ctx.logger) {
                ctx.logger->info("[wallet.sendtoaddress] TX " + sent_txid +
                               " - accepted=" + (submit_result.accepted() ? "true" : "false"));
            }

            return result;
        }

        // Preview mode (preview=true)
        result["status"] = "preview";
        result["note"] = "Preview mode - omit preview=true to sign and broadcast";
        result["amount"] = amount_din;
        result["amount_una"] = static_cast<din::Json::UInt64>(parsed_amount_una);
        result["estimated_fee"] = static_cast<double>(estimated_fee) / 1e8;
        result["fee_rate"] = fee_rate;
        result["fee_auto_estimated"] = fee_auto_estimated;
        result["inputs"] = static_cast<int>(selected_utxos.size());
        result["outputs"] = 2;  // Payment + change
        result["to"] = address;

        if (change_amount > 546) {
            result["change"] = static_cast<double>(change_amount) / 1e8;
            result["change_address"] = change_address;
        }

        result["available_keys"] = static_cast<int>(available_keys);
        if (recovered_v3_send && RefuseAfterLegacyTransparentRead(ctx, wallet_service, result))
            return result;

        if (ctx.logger) {
            ctx.logger->info("[wallet.sendtoaddress] Preview: " + std::to_string(amount_din) +
                           " DIN to " + address);
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Send failed: ") + e.what();
        if (ctx.logger) {
            ctx.logger->error("[wallet.sendtoaddress] Exception: " + std::string(e.what()));
        }
    }

    return result;
}

/**
 * wallet.sendmany - Send to multiple addresses in a single transaction
 *
 * Phase 33.4: Batch payments support
 */
static din::Json SendManyWithWalletOwner(const ExecutionContext& ctx, const din::Json& params,
    const std::shared_ptr<dinero::WalletService>& required_service,
    const dinero::WalletSigningIdentity* required_identity,
    dinero::WalletRequestDispatchMode dispatch_mode = dinero::WalletRequestDispatchMode::Submit) {
    din::Json result;
    if (RefuseIfSafeMode(ctx, result)) return result;  // spec Fatal §3

    // params[0] = { "address1": amount1, "address2": amount2, ... }
    // params[1] = optional fee_rate
    const bool requested = params.isObject();
    if (!requested && (!params.isArray() || params.empty() || !params[0].isObject())) {
        result["error"] = "Usage: wallet.sendmany {\"address1\": amount1, \"address2\": amount2, ...} [fee_rate]";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    // v8.2.5: a completed full-archive v3 recovery (legacy class) or a
    // native-complete v3 wallet pays through the same receipt-fenced owner as
    // wallet.sendtoaddress: its coins are the certified inventory and its
    // change goes to an already-covered address, never a derived one.
    bool recovered_v3_send = false;
    bool native_v3_send = false;
#if DINERO_WALLET_RAW_ORCHARD
    if (ctx.daemon->chainstate) {
        auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (source && source->HasFullArchiveWalletIndexV3()) {
            auto use = dinero::WalletService::AcquireWalletUse(wallet_service);
            auto lease = use->Wallet().AcquireDatabaseLease();
            recovered_v3_send = lease->TypedTransparentState() ==
                dinero::WalletManager::LegacyTransparentState::Complete;
            native_v3_send = recovered_v3_send &&
                lease->NativeV3TransparentState() == dinero::WalletManager::NativeV3State::Complete;
        }
    }
#endif
    // True when the wallet cannot pay now (result carries the refusal).
    const auto spend_refused = [&]() -> bool {
        if (!recovered_v3_send) return RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result);
        if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) return true;
        auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (!source || !source->RecoveredV3TransparentSendSourceReady()) {
            result["error"] = "Recovered payment selected source unavailable";
            result["error_code"] = "wallet_v3_send_source_unavailable";
            return true;
        }
#if DINERO_WALLET_RAW_ORCHARD
        if (native_v3_send && !wallet_service->get().isWalletLocked() &&
            !rpc_context_native_v3_ordinary_inventory_ready(ctx, wallet_service->get().getCurrentWalletName())) {
            result["error"] = dinero::WalletManager::kNativeWalletSendUnavailableOnV3;
            result["error_code"] = "wallet_native_send_unavailable_on_v3";
            result["retryable"] = false;
            return true;
        }
#endif
        return false;
    };

    try {
        if (spend_refused()) return result;
        if(required_identity && (!required_service || required_service!=wallet_service || !requested))
            throw std::runtime_error("Bound payment wallet service or request format changed");
        // Retain the actual manager through all synchronous callbacks. This
        // lifetime owner holds no wallet database/key or selected-chain lock.
        const auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet_service);
        if(wallet_use->Wallet().isWalletLocked())
            throw std::runtime_error("Wallet is locked. Use wallet.unlock first.");
        auto signing_identity=dinero::CaptureWalletSigningIdentity(wallet_use->Wallet(),ctx.walletName);
        if(required_identity && (required_identity->session==0 || required_identity->name.empty() ||
            signing_identity.name!=required_identity->name || signing_identity.session!=required_identity->session))
            throw std::runtime_error("Bound payment selected wallet session changed");
        if(required_identity) {
            signing_identity.database_id=required_identity->database_id;
            if(signing_identity.database_id) {
                auto lease=wallet_use->Wallet().AcquireDatabaseLease();
                if(lease->Session()!=signing_identity.session || lease->WalletName()!=signing_identity.name ||
                   lease->ReadDeliveryIdentity()!=*signing_identity.database_id)
                    throw std::runtime_error("Bound payment payer database changed");
            }
        }
        din::Json recipients_obj = requested ? din::Json() : params[0];
        double fee_rate = 1.0;
        std::optional<dinero::PendingPaymentRequest> request_binding;
        if (requested) {
            const auto fields = [](const din::Json& object, std::vector<std::string> expected) {
                if (!object.isObject()) throw std::runtime_error("Payment request requires an object");
                auto actual = object.getMemberNames();std::sort(actual.begin(),actual.end());std::sort(expected.begin(),expected.end());
                if (actual != expected) throw std::runtime_error("Payment request fields are incomplete or unknown");
            };
            const auto integer = [](const din::Json& value) -> uint64_t {
                if ((value.type()!=::Json::intValue && value.type()!=::Json::uintValue) ||
                    (value.type()==::Json::intValue && value.asInt64()<0))
                    throw std::runtime_error("Payment request requires unsigned integer amounts and fees");
                const auto amount=value.asUInt64();
                if(amount>dinero::MAX_SUPPLY_UNA_CONST)throw std::runtime_error("Payment request integer exceeds supply");
                return amount;
            };
            fields(params,{"recipients","request"});
            const auto& binding=params["request"];
            std::vector<std::string> request_fields={"domain","owner","id","fee_rate_hint","maximum_fee_una","audit_context"};
            if(binding.isMember("pool_origins"))request_fields.push_back("pool_origins");
            fields(binding,request_fields);
            if(!binding["domain"].isString() ||
               (binding["domain"].asString()!="vault_withdrawal" && binding["domain"].asString()!="pool_payout" &&
                binding["domain"].asString()!="swap_funding") ||
               !binding["owner"].isString() || !binding["id"].isString() || !binding["audit_context"].isString())
                throw std::runtime_error("Payment request domain or identity type invalid");
            dinero::PendingPaymentRequest request;
            request.domain=binding["domain"].asString()=="swap_funding"
                ? dinero::PendingPaymentRequestDomain::SwapFunding
                : binding["domain"].asString()=="pool_payout"
                    ? dinero::PendingPaymentRequestDomain::PoolPayout
                    : dinero::PendingPaymentRequestDomain::VaultWithdrawal;
            // A generic selected-wallet send cannot act as the swap adapter.
            // The caller must retain and supply the intended live wallet owner;
            // durable swap enrollment remains the adapter's responsibility.
            if(request.domain==dinero::PendingPaymentRequestDomain::SwapFunding &&
               (!required_identity || !required_identity->database_id))
                throw std::runtime_error("Swap funding requires bound wallet dispatch");
            std::vector<uint8_t> owner,id;
            const auto owner_hex=binding["owner"].asString(),id_hex=binding["id"].asString();
            if(owner_hex.size()!=64 || id_hex.size()!=32 || !util::unhex(owner_hex,owner) || !util::unhex(id_hex,id) || owner.size()!=32 || id.size()!=16)
                throw std::runtime_error("Payment request identity encoding invalid");
            std::copy(owner.begin(),owner.end(),request.owner.begin());std::copy(id.begin(),id.end(),request.id.begin());
            request.fee_rate_hint=integer(binding["fee_rate_hint"]);
            request.maximum_fee_una=integer(binding["maximum_fee_una"]);
            request.audit_context=binding["audit_context"].asString();
            if(binding.isMember("pool_origins")) {
                const auto& origins=binding["pool_origins"];
                if(request.domain!=dinero::PendingPaymentRequestDomain::PoolPayout ||
                   !origins.isArray() || origins.empty() || origins.size()>256)
                    throw std::runtime_error("Pool allocation reference list invalid");
                for(const auto& value:origins) {
                    std::vector<uint8_t> bytes;std::array<uint8_t,32> origin{};
                    if(!value.isString() || value.asString().size()!=64 ||
                       !util::unhex(value.asString(),bytes) || bytes.size()!=origin.size())
                        throw std::runtime_error("Pool allocation reference encoding invalid");
                    std::copy(bytes.begin(),bytes.end(),origin.begin());request.pool_origins.push_back(origin);
                }
            }
            fee_rate=static_cast<double>(request.fee_rate_hint ? request.fee_rate_hint : 1);
            if(dispatch_mode==dinero::WalletRequestDispatchMode::RetainOnly &&
               request.domain!=dinero::PendingPaymentRequestDomain::SwapFunding)
                throw std::runtime_error("Retain-only dispatch requires a bound swap funding request");
            request_binding=std::move(request);
            if(!params["recipients"].isArray() || params["recipients"].empty() || params["recipients"].size()>4096)
                throw std::runtime_error("Payment recipient list invalid");
            for(const auto& recipient:params["recipients"]) {
                fields(recipient,{"address","amount_una"});
                if(!recipient["address"].isString())throw std::runtime_error("Payment recipient address type invalid");
                (void)integer(recipient["amount_una"]);
            }
        }

        if (!requested && params.size() >= 2) {
            if (!params[1].isNumeric()) { result["error"] = "Invalid fee rate"; return result; }
            fee_rate = params[1].asDouble();
        }
        const double max_safe_rate = static_cast<double>(
            dinero::MAX_SUPPLY_UNA_CONST / dinero::consensus::MAX_BLOCK_WEIGHT);
        if (!std::isfinite(fee_rate) || fee_rate <= 0 || fee_rate > max_safe_rate) {
            result["error"] = "Invalid fee rate: outside safe transaction fee range";
            return result;
        }

        // Parse recipients using getMemberNames() for jsoncpp iteration
        std::vector<dinero::TransactionBuilder::Recipient> recipients;
        int64_t total_amount = 0;

        if (requested) {
            for (const auto& row : params["recipients"]) {
                const auto amount=row["amount_una"].asUInt64();
                if(!amount || amount>dinero::MAX_SUPPLY_UNA_CONST-static_cast<uint64_t>(total_amount))
                    throw std::runtime_error("Payment recipient amount invalid");
                recipients.push_back({row["address"].asString(),static_cast<int64_t>(amount)});
                total_amount+=static_cast<int64_t>(amount);
            }
        } else {
        auto member_names = recipients_obj.getMemberNames();
        if (member_names.size() > 4096) { result["error"] = "Payment recipient capacity exceeded"; return result; }
        for (const auto& address : member_names) {
            uint64_t amount_una = 0; std::string error;
            if (!dinero::rpc::ParseDinAmountToUna(recipients_obj[address], amount_una, error) ||
                amount_una > dinero::MAX_SUPPLY_UNA_CONST - static_cast<uint64_t>(total_amount)) {
                result["error"] = "Invalid amount for address: " + address + ": " + error;
                return result;
            }
            recipients.push_back({address, static_cast<int64_t>(amount_una)});
            total_amount += static_cast<int64_t>(amount_una);
        }
        }

        if (recipients.empty()) {
            result["error"] = "No recipients specified";
            return result;
        }

        dinero::PendingPaymentIntent intent{recipients.front().address, static_cast<uint64_t>(recipients.front().amount), ""};
        for (size_t i = 1; i < recipients.size(); ++i)
            intent.additional_recipients.push_back({recipients[i].address, static_cast<uint64_t>(recipients[i].amount)});
        intent.request=request_binding;
        if (intent.request) {
            // Resolve the exact retained origin before chain access, new coin
            // selection, address issuance, signing or transaction ingress.
            const auto retained=dinero::FindRetainedWalletPayment(wallet_service->get(),signing_identity,intent);
            if(retained) {
                result["txid"]=retained->txid;result["hex"]=util::hex(retained->signed_body);
                result["payment_retained"]=true;result["status"]="retained_request";
                result["submitted_this_call"]=false;result["submission_status"]="not_attempted";
                result["total_amount_una"]=static_cast<din::Json::UInt64>(total_amount);
                result["fee_paid_una"]=static_cast<din::Json::UInt64>(retained->fee_una);
                return result;
            }
        }

        if (!ctx.daemon->chainstate) {
            result["error"] = "Chainstate service not available";
            return result;
        }

        auto chainstate_service = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (!chainstate_service || !chainstate_service->utxoIndex()) {
            result["error"] = "UTXO index not available";
            return result;
        }

        const auto source_use=dinero::ChainstateService::AcquireWalletIndexUse(chainstate_service);

        if (ctx.logger) {
            ctx.logger->info("[wallet.sendmany] Preparing batch transaction to " +
                           std::to_string(recipients.size()) + " recipients");
        }

        if (!recovered_v3_send &&
            RefuseWhilePrivateAccountsAreBehind(wallet_use->Wallet(), *chainstate_service, kPrivateAccountsWait, result))
            return result;

        // Get wallet UTXOs — same path as sendtoaddress.
        // listUnspentUTXOs now excludes immature coinbase outputs (Bug Fix 1) and
        // stale/spent UTXOs not present in the chain UTXO index (Bug Fix 2).
        auto utxos = wallet_service->get().listUnspentUTXOs(1, 9999999);
        if (utxos.empty()) {
            result["error"] = "No confirmed UTXOs available";
            return result;
        }

        size_t sendmany_mempool_spent_filtered = 0;
        size_t sendmany_locked_filtered = 0;
        size_t sendmany_forest_filtered = 0;

        // Filter out mempool-spent and locked UTXOs (mirrors sendtoaddress STEP 3).
        auto mempool_service_sm = std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool);
        if (mempool_service_sm) {
            const auto& mempool_sm = mempool_service_sm->mempool();
            utxos.erase(
                std::remove_if(utxos.begin(), utxos.end(),
                    [&mempool_sm, &sendmany_mempool_spent_filtered](const dinero::WalletManager::WalletUTXO& u) {
                        OutPoint op(dinero::TxId(uint256::FromHexUnsafe(u.txid)), u.vout);
                        const bool spent_in_mempool = mempool_sm.isOutputSpentInMempool(op);
                        if (spent_in_mempool) {
                            ++sendmany_mempool_spent_filtered;
                        }
                        return spent_in_mempool;
                    }),
                utxos.end()
            );
            const auto reserved = utxos.empty() ? std::set<std::string>{} : ReservedCoins(wallet_service->get());
            utxos.erase(
                std::remove_if(utxos.begin(), utxos.end(),
                    [&sendmany_locked_filtered, &reserved](const dinero::WalletManager::WalletUTXO& u) {
                        const bool locked = reserved.contains(u.txid + ":" + std::to_string(u.vout));
                        if (locked) {
                            ++sendmany_locked_filtered;
                        }
                        return locked;
                    }),
                utxos.end()
            );
        }

        // Bug Fix 3: Derive private keys using deriveKeyForScriptPubKey() (same as
        // sendtoaddress Phase 34.3) instead of the old listAddresses() loop.
        // The old loop silently skipped UTXOs for which the wallet has no key,
        // causing "Missing private key for UTXO" failures during signing.
        // We also enforce the spendable + is_mature gate here so non-spendable
        // UTXOs are never passed to the transaction builder.
        // Bug Fix 4: Build candidate_utxos in parallel so the builder uses EXACTLY
        // the same pre-filtered set (avoids "Missing private key" when builder selects
        // a stale/CT UTXO outside the signable candidate set).
        std::vector<dinero::CanonicalWalletUTXO> candidate_utxos;
        int signable_count = 0;
        for (const auto& utxo : utxos) {
            // Skip non-spendable (immature, out-of-confirmation-range, etc.)
            if (!utxo.spendable || !utxo.is_mature) continue;
            // Skip CT outputs — transparent sendmany cannot spend them
            if (utxo.is_confidential) continue;

            std::string forest_reason;
            if (!WalletUtxoIsPresentInLiveUtreexoForest(utxo, chainstate_service, &forest_reason)) {
                ++sendmany_forest_filtered;
                if (ctx.logger) {
                    ctx.logger->debug("[wallet.sendmany] Skipping UTXO absent from live Utreexo forest: " +
                                      utxo.txid.substr(0, 16) + ":" + std::to_string(utxo.vout) +
                                      " (" + forest_reason + ")");
                }
                continue;
            }

            if (utxo.script_pubkey.empty()) {
                if (ctx.logger) {
                    ctx.logger->debug("[wallet.sendmany] Skipping UTXO with empty scriptPubKey: " +
                                      utxo.txid.substr(0, 16) + ":" + std::to_string(utxo.vout));
                }
                continue;
            }

            // Presence preflight only. The actual signing owner revalidates
            // every selected key and the captured session after coin selection.
            auto key=wallet_service->get().resolveSigningKeyForScriptPubKey(utxo.script_pubkey);
            if(!key || key->secret.empty())continue;

            // Build CanonicalWalletUTXO for coin selection (mirrors sendtoaddress).
            // listUnspentUTXOs() is already filtered by the wallet's canonical view
            // of spendable confirmed outputs, so we intentionally do not hard-reject
            // coins that happen to be missing from UTXOPositionIndex metadata on
            // long-lived wallets. Live EpycOne testing on Apr 15 2026 showed that
            // this extra gate could discard valid mature coinbase UTXOs and make
            // sendmany unusable even though wallet.sendtoaddress still worked.
            if (!utxo.script_pubkey.empty()) {
                dinero::CanonicalWalletUTXO canonical;
                canonical.txid = dinero::uint256::FromHexUnsafe(utxo.txid);
                canonical.vout = utxo.vout;
                canonical.value = dinero::AmountUna::Una(utxo.amount_una);
                canonical.path = utxo.derivation_path;
                canonical.height = utxo.height;
                canonical.is_coinbase = utxo.is_coinbase;
                // Convert hex scriptPubKey to binary
                const std::string& hex = utxo.script_pubkey;
                canonical.spk.reserve(hex.size() / 2);
                for (size_t i = 0; i + 1 < hex.size(); i += 2) {
                    canonical.spk.push_back(static_cast<uint8_t>(
                        std::stoi(hex.substr(i, 2), nullptr, 16)));
                }
                candidate_utxos.push_back(std::move(canonical));
            }
            ++signable_count;
        }

        if (signable_count == 0) {
            std::ostringstream error;
            error << "No spendable transparent mature UTXOs with signing keys available";
            if (sendmany_forest_filtered > 0 || sendmany_mempool_spent_filtered > 0 || sendmany_locked_filtered > 0) {
                error << " (missing_from_live_forest=" << sendmany_forest_filtered
                      << ", spent_in_mempool=" << sendmany_mempool_spent_filtered
                      << ", locked=" << sendmany_locked_filtered << ")";
            }
            result["error"] = error.str();
            return result;
        }

        // Build transaction using only our pre-filtered candidate UTXOs so that
        // the builder never selects stale/CT/immature inputs we have no key for.
        dinero::TransactionBuilder builder(chainstate_service->utxoIndex());
        // The builder's vsize estimator can undercount the final serialized size
        // on some wallet states. Start conservatively, then rebuild with a higher
        // fee rate if mempool policy still rejects the transaction as too cheap.
        double effective_fee_rate = std::max(fee_rate * 6.0, fee_rate + 1.0);
        // A v3 wallet owns only scripts its sealed receipts proved: change goes
        // to a pooled change address (native), else to an owned candidate
        // address whose key this seed resolves (legacy class). Deriving a new
        // script would invalidate the receipts and leave change unscanned.
        std::string change_address;
        if (recovered_v3_send) {
            auto lease = wallet_use->Wallet().AcquireDatabaseLease();
            if (lease->Session() != signing_identity.session || lease->WalletName() != signing_identity.name)
                throw std::runtime_error("Recovered payment wallet selection changed");
            auto pin = lease->CopyRecoverySeed(signing_identity.session);
            if (native_v3_send) change_address = lease->NativeV3PooledChangeAddress(*pin);
            for (const auto& coin : utxos) {
                if (!change_address.empty()) break;
                if (coin.address.empty() || coin.script_pubkey.empty()) continue;
                auto recorded = wallet_use->Wallet().getScriptPubKeyForAddress(coin.address);
                if (!recorded || *recorded != coin.script_pubkey) continue;
                auto key = lease->ResolveSigningKey(coin.script_pubkey, *pin);
                if (key && key->secret.size() == 32) change_address = coin.address;
            }
            if (change_address.empty()) {
                result["error"] = "Recovered transparent wallet has no existing owned change address";
                result["error_code"] = "wallet_v3_change_owner_unavailable";
                return result;
            }
        } else {
            // A payment that cannot be made must not use up a change address:
            // someone who keeps asking would use up one after the other. Build
            // it once with the recipient's address in that place.
            dinero::TransactionBuilder::BuildOptions trial;
            trial.fee_rate = effective_fee_rate;
            trial.change_address = recipients.front().address;
            trial.candidate_utxos = candidate_utxos;
            if (!std::isfinite(effective_fee_rate) || effective_fee_rate > max_safe_rate) {
                result["error"] = "Required fee rate exceeds safe transaction fee range";
                return result;
            }
            const auto possible = builder.PreviewTransaction(recipients, trial);
            if (!possible.success) {
                result["error"] = "Transaction build failed: " + possible.error;
                return result;
            }
            if (intent.request && static_cast<uint64_t>(possible.fee) > intent.request->maximum_fee_una) {
                result["error"] = "Payment exceeds explicit request fee limit";
                return result;
            }
            if (RefuseWhilePrivateAccountsAreBehind(wallet_use->Wallet(), *chainstate_service, {}, result)) return result;
            change_address = wallet_service->get().getNewAddress("change", "taproot");
        }

        dinero::TransactionBuilder::BuildResult build_result;
        dinero::TxRejectCode last_reject_code = dinero::TxRejectCode::OK;
        std::string last_reject_reason;
        constexpr int kMaxFeeAttempts = 4;
        int fee_attempt = 0;
        dinero::UnsignedTransaction unsigned_tx;

        // Broadcast through canonical ingress interface (Step 5).
        if (!ctx.daemon->tx_ingress) {
            result["error"] = "Transaction ingress not available";
            return result;
        }

        for (; fee_attempt < kMaxFeeAttempts; ++fee_attempt) {
            if (!std::isfinite(effective_fee_rate) || effective_fee_rate > max_safe_rate) {
                result["error"] = "Required fee rate exceeds safe transaction fee range";
                return result;
            }
            dinero::TransactionBuilder::BuildOptions options;
            options.fee_rate = effective_fee_rate;
            options.change_address = change_address;
            options.candidate_utxos = candidate_utxos;  // Bug Fix 4

            build_result = builder.PreviewTransaction(recipients, options);
            if (!build_result.success) {
                result["error"] = "Transaction build failed: " + build_result.error;
                return result;
            }

            unsigned_tx = dinero::UnsignedTransaction{};
            unsigned_tx.tx=build_result.transaction;
            unsigned_tx.selected_utxos=build_result.selected_utxos;
            unsigned_tx.fee=build_result.fee;unsigned_tx.change_amount=build_result.change_amount;
            unsigned_tx.change_address=build_result.change_address;unsigned_tx.signals_rbf=build_result.is_rbf_enabled;
            if(intent.request && static_cast<uint64_t>(unsigned_tx.fee)>intent.request->maximum_fee_una) {
                result["error"]="Payment exceeds explicit request fee limit";return result;
            }
            if (spend_refused()) return result;
            auto signed_result=intent.request
                ? dinero::SignWalletRequestPreview(wallet_service->get(),signing_identity,unsigned_tx,intent)
                : dinero::SignWalletTransaction(wallet_service->get(),signing_identity,unsigned_tx);
            if(!signed_result.success){result["error"]="Transaction signing failed: "+signed_result.error;return result;}
            build_result.transaction=std::move(signed_result.signed_tx.tx);

            const auto preflight = ctx.daemon->tx_ingress->Test(build_result.transaction, dinero::TxOrigin::WALLET);
            if (!preflight) { result["error"] = "Transaction preflight unavailable"; return result; }
            const auto& submit_result = *preflight;
            if (!submit_result.rejected()) {
                break;
            }

            last_reject_code = submit_result.code;
            last_reject_reason = submit_result.message;

            if (submit_result.code != dinero::TxRejectCode::INSUFFICIENT_FEE ||
                fee_attempt + 1 >= kMaxFeeAttempts) {
                result["error"] = "Transaction preflight refused: " + last_reject_reason;
                result["reject_code"] = TxRejectCodeToString(last_reject_code);
                result["reject_reason"] = last_reject_reason;
                return result;
            }

            if (ctx.logger) {
                ctx.logger->warning(
                    "[wallet.sendmany] Rebuilding before submission after insufficient-fee preflight at " +
                    std::to_string(effective_fee_rate) + " sat/vB: " + submit_result.message);
            }

            effective_fee_rate = std::max(effective_fee_rate * 2.0, effective_fee_rate + 1.0);
        }

        if (spend_refused()) return result;
        auto retained = chainstate_service->signAndStageWalletPayment(wallet_use->Wallet(), signing_identity, unsigned_tx, intent);
        if (!retained.success) { result["error"] = "Payment retention failed: " + retained.error; return result; }
        build_result.transaction = std::move(retained.signed_tx.tx);
        const std::string txid = build_result.transaction.GetTxid().AsUint256().GetHex();
        result["txid"] = txid;
        result["payment_retained"] = true;
        if(dispatch_mode==dinero::WalletRequestDispatchMode::RetainOnly) {
            result["hex"]=util::hex(build_result.transaction.Serialize(dinero::TxSerializationMode::WithWitness));
            result["submitted_this_call"]=false;result["submission_status"]="not_attempted";
            result["status"]="retained_request";
            result["total_amount_una"]=static_cast<din::Json::UInt64>(total_amount);
            result["fee_paid_una"]=static_cast<din::Json::UInt64>(retained.signed_tx.fee);
            return result;
        }
        if(intent.request) {
            result["submitted_this_call"]=true;
            result["submission_status"]="outcome_unknown";
            result["total_amount_una"]=static_cast<din::Json::UInt64>(total_amount);
            result["fee_paid_una"]=static_cast<din::Json::UInt64>(retained.signed_tx.fee);
        }
        // Actual admission occurs exactly once, after durable ownership. A
        // concurrent policy/chain change cannot trigger another exposed body.
        const auto submitted = ctx.daemon->tx_ingress->Submit(build_result.transaction, dinero::TxOrigin::WALLET);
        if(intent.request) result["submission_status"]=submitted.rejected()?"rejected":"accepted";
        if (submitted.rejected()) {
            result["error"] = "Retained payment rejected by mempool";
            result["reject_code"] = TxRejectCodeToString(submitted.code);
            result["reject_reason"] = submitted.message;
            return result;
        }

        result["txid"] = txid;
        result["recipients"] = static_cast<int>(recipients.size());
        result["total_amount"] = static_cast<double>(total_amount) / 1e8;
        result["fee"] = static_cast<double>(build_result.fee) / 1e8;
        result["fee_rate"] = effective_fee_rate;
        result["fee_attempts"] = fee_attempt + 1;

        if (ctx.logger) {
            ctx.logger->info("[wallet.sendmany] Batch transaction broadcast: " + txid +
                             " (fee_rate=" + std::to_string(effective_fee_rate) +
                             ", attempts=" + std::to_string(fee_attempt + 1) + ")");
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Sendmany failed: ") + e.what();
    }

    return result;
}

din::Json rpc_context_wallet_sendmany(const ExecutionContext& ctx,const din::Json& params) {
    return SendManyWithWalletOwner(ctx,params,{},nullptr);
}

din::Json dinero::DispatchBoundWalletRequest(const ExecutionContext& ctx,const din::Json& params,
    const std::shared_ptr<WalletService>& service,const WalletSigningIdentity& identity, WalletRequestDispatchMode mode) {
    return SendManyWithWalletOwner(ctx,params,service,&identity,mode);
}

/**
 * wallet.utxoproof - Get Utreexo inclusion proof for a wallet UTXO
 *
 * This is a Dinero-specific extension that provides Utreexo proofs
 * for wallet UTXOs, enabling stateless verification.
 */
din::Json rpc_context_wallet_utxoproof(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty()) {
        result["error"] = "Usage: wallet.utxoproof <txid:vout> or wallet.utxoproof <txid> <vout>";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->chainstate) {
        result["error"] = "Chainstate service not available";
        return result;
    }

    auto chainstate_service = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
    if (!chainstate_service) {
        result["error"] = "UTXO index not available";
        return result;
    }

    try {
        std::string txid;
        uint32_t vout = 0;
        size_t consumed = 0;
        std::string parse_error;
        if (!ParseUtxoRefParams(params, txid, vout, consumed, parse_error)) {
            result["error"] = parse_error;
            return result;
        }
        (void)consumed;
        if (txid.size() != 64 || txid.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
            result["error"] = "Invalid txid: expected 32-byte hexadecimal value";
            return result;
        }

        // The v2 wallet index rows of an unmigrated full-archive legacy
        // wallet are not current; never answer a wallet amount from them.
        if (const auto wallet_service = ctx.daemon->wallet
                ? std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet) : nullptr;
            wallet_service && wallet_service->hasActiveWallet()) {
            auto use = dinero::WalletService::AcquireWalletUse(wallet_service);
            if (use->Wallet().AcquireDatabaseLease()->LegacyV3UpgradeRequired()) {
                MarkLegacyBalanceNotCurrent(result,
                    LegacyBalanceNotCurrent(LegacyBalanceNotCurrent::UpgradeRequired{}));
                return result;
            }
            if (use->Wallet().AcquireDatabaseLease()->SecondWalletOnSnapshotNode()) {
                MarkLegacyBalanceNotCurrent(result,
                    LegacyBalanceNotCurrent(LegacyBalanceNotCurrent::SecondOnSnapshot{}));
                return result;
            }
        }

        // The index is a recognition check only. Its metadata is not the
        // authority for a proof. Release index use before selected capture.
        {
            const auto index_use = dinero::ChainstateService::AcquireWalletIndexUse(chainstate_service);
            const auto utxo = index_use->Index().GetUTXO(
                dinero::TxId(uint256::FromHexUnsafe(txid)), vout);
            if (!utxo) {
                result["error"] = "UTXO not found: " + txid + ":" + std::to_string(vout);
                return result;
            }
        }

        // Delegate to canonical proof generation path.
        din::Json proof_params = din::arr();
        proof_params.append(txid);
        proof_params.append(vout);
        din::Json proof_result = din::rpc_getutxoproof(ctx, proof_params);
        if (proof_result.isMember("error")) {
            result["error"] = "Failed to generate UTXO proof: " + ExtractRpcErrorMessage(proof_result);
            return result;
        }
        const auto current_height = proof_result["height"].asUInt64();
        const auto created_height = proof_result["created_height"].asUInt64();
        result["txid"] = txid;
        result["vout"] = vout;
        result["amount_una"] = proof_result["amount_una"];
        result["amount"] = static_cast<double>(proof_result["amount_una"].asInt64()) / 1e8;
        result["height"] = proof_result["created_height"];
        result["confirmations"] = static_cast<Json::UInt64>(
            current_height >= created_height ? current_height - created_height + 1 : 0);
        result["is_coinbase"] = proof_result["coinbase"];
        result["tip_height"] = proof_result["height"];
        result["utreexo_proof"] = proof_result;
        result["utreexo_root"] = proof_result["accumulator_root"];
        result["tip_hash"] = proof_result["block_hash"];

        if (ctx.logger) {
            ctx.logger->debug("[wallet.utxoproof] Generated proof for " + txid + ":" + std::to_string(vout) +
                              " bound_root=" + result["utreexo_root"].asString().substr(0, 16) +
                              " tip=" + result["tip_hash"].asString().substr(0, 16));
        }

    } catch (const std::exception& e) {
        result = din::obj();
        result["error"] = std::string("Failed to get UTXO proof: ") + e.what();
    }

    return result;
}

/**
 * wallet.getproofbundle - Batch-fetch Utreexo inclusion proofs for all wallet UTXOs.
 *
 * Returns a root-bound proof bundle: one proof per unspent UTXO plus the
 * accumulator root and chain context they are valid against. Clients store
 * the root and call wallet.proofstatus to detect staleness.
 *
 * Optional parameters (JSON object):
 *   min_confirmations (int, default 1)
 *   spendable_only (bool, default true)
 *   max_utxos (uint, default 500)
 *
 * Response:
 *   {
 *     "accumulator_root": hex,      // Root all proofs are valid against
 *     "block_hash": hex,            // Tip hash at generation time
 *     "height": uint,               // Tip height at generation time
 *     "stump_num_leaves": uint,     // Compact Utreexo state leaf count
 *     "stump_roots": [hex, ...],    // Compact Utreexo state roots
 *     "utxo_count": uint,           // Number of UTXOs proven
 *     "truncated": bool,            // true if max_utxos reached
 *     "proofs": [
 *       { "txid", "vout", "amount_una", "amount_unas", "script_pubkey",
 *         "leaf_hash", "position", "num_leaves", "siblings": [...],
 *         "success": bool }
 *     ]
 *   }
 */
din::Json rpc_context_wallet_getproofbundle(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    if (!ctx.daemon->chainstate) {
        result["error"] = "Chainstate service not available";
        return result;
    }

    auto chainstate_service = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
    if (!chainstate_service) {
        result["error"] = "Failed to cast chainstate service";
        return result;
    }

    // Parse options
    int min_confirmations = 1;
    bool spendable_only = true;
    uint32_t max_utxos = 500;

    if (!params.empty() && params[0].isObject()) {
        const din::Json& opts = params[0];
        if (opts.isMember("min_confirmations") && opts["min_confirmations"].isInt()) {
            min_confirmations = std::max(0, opts["min_confirmations"].asInt());
        }
        if (opts.isMember("spendable_only") && opts["spendable_only"].isBool()) {
            spendable_only = opts["spendable_only"].asBool();
        }
        if (opts.isMember("max_utxos") && opts["max_utxos"].isUInt()) {
            max_utxos = std::min(opts["max_utxos"].asUInt(), uint32_t(2000));
        }
    }

    try {
        auto wallet_use = dinero::WalletService::AcquireWalletUse(wallet_service);
        auto& mgr = wallet_use->Wallet();
        uint64_t wallet_session;
        std::vector<dinero::WalletManager::WalletUTXO> utxos;
        {
            // listUnspentUTXOs consults the wallet index; pin its service owner
            // before taking wallet database locks, then release both before capture.
            const auto index_use = dinero::ChainstateService::AcquireWalletIndexUse(chainstate_service);
            auto lease = mgr.AcquireDatabaseLease(); wallet_session = lease->Session();
            utxos = mgr.listUnspentUTXOs(min_confirmations, 9999999);
        } // Release wallet locks before selected-chain capture.


        if (spendable_only) {
            utxos.erase(
                std::remove_if(utxos.begin(), utxos.end(),
                    [](const dinero::WalletManager::WalletUTXO& u) { return !u.spendable; }),
                utxos.end());
        }

        bool truncated = false;
        if (utxos.size() > max_utxos) {
            utxos.resize(max_utxos);
            truncated = true;
        }

        // Batch-generate proofs via the canonical path
        din::Json proof_input = din::arr();
        for (const auto& utxo : utxos) {
            din::Json item;
            item["txid"] = utxo.txid;
            item["vout"] = utxo.vout;
            proof_input.append(item);
        }

        din::Json batch_params = din::arr();
        batch_params.append(proof_input);

        const auto batch = din::rpc_getutxoproofs_batch(ctx, batch_params);
        if (batch.isMember("error")) {
            result["error"] = "Proof generation failed: " + ExtractRpcErrorMessage(batch); return result;
        }
        // All coin metadata comes from the same canonical capture as the proof.
        // The wallet row selected an outpoint; it is not a source of proof fields.
        din::Json proofs = din::arr(); size_t successful = 0;
        for (const auto& item : batch["proofs"]) {
            din::Json entry;
            for (const auto* key : {"txid", "vout", "success", "error_code", "error"})
                if (item.isMember(key)) entry[key] = item[key];
            if (item["success"].asBool()) {
                const auto& proof = item["proof"];
                for (const auto* key : {"leaf_hash", "position", "num_leaves", "siblings",
                        "script_pubkey", "created_height", "coinbase", "amount_una"}) entry[key] = proof[key];
                entry["amount_unas"] = proof["amount_una"];
                ++successful;
            }
            proofs.append(entry);
        }
        {
            auto lease = mgr.AcquireDatabaseLease();
            if (lease->Session() != wallet_session) {
                result["error"] = "Wallet changed during proof generation"; result["retryable"] = true; return result;
            }
        }
        result["accumulator_root"] = batch["utreexo_root"];
        for (const auto* key : {"height", "block_hash", "stump_num_leaves", "stump_roots",
                                "num_leaves", "num_roots", "roots"}) result[key] = batch[key];
        result["proofs"] = proofs; result["truncated"] = truncated;
        result["utxo_count"] = static_cast<Json::UInt64>(successful);

    } catch (const std::exception& e) {
        result = din::Json();
        result["error"] = std::string("Failed to generate proof bundle: ") + e.what();
    }

    return result;
}

/**
 * wallet.proofstatus - Check if a previously-fetched proof root is still current.
 *
 * Lightweight RPC for proof lifecycle management. Clients call this to know
 * whether their cached proofs need refreshing without fetching new proofs.
 *
 * Parameters:
 *   <accumulator_root> (hex string) - The root the client holds
 *
 * Response:
 *   {
 *     "stale": bool,              // true if root no longer matches tip
 *     "client_root": hex,         // Echo back for confirmation
 *     "current_root": hex,        // Current accumulator root
 *     "current_height": uint,     // Current tip height
 *     "current_block_hash": hex   // Current tip hash
 *   }
 */
din::Json rpc_context_wallet_proofstatus(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;
    std::vector<unsigned char> client_root;
    if (!params.isArray() || params.size()!=1 || !params[0].isString() ||
        params[0].asString().size()!=64 ||
        ![](const std::string& hex) {
            return std::all_of(hex.begin(),hex.end(),[](unsigned char c) {
                return (c>='0' && c<='9') || (c>='a' && c<='f') || (c>='A' && c<='F');
            });
        }(params[0].asString()) || !util::unhex(params[0].asString(),client_root) ||
        client_root.size()!=32) {
        result["error"] = "Usage: wallet.proofstatus <32-byte accumulator_root_hex>";
        return result;
    }
    const auto service=ctx.daemon
        ?std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate):nullptr;
    if (!service) {
        result["error"] = "Chainstate service not available";
        return result;
    }
    const auto snapshot=service->getUtreexoRpcSnapshot();
    if (!snapshot.ok()) {
        result["error"] = "Selected accumulator snapshot unavailable";
        return result;
    }
    result["stale"] = (client_root!=snapshot->commitment);
    result["client_root"] = util::hex(client_root);
    result["current_root"] = util::hex(snapshot->commitment);
    result["current_height"] = snapshot->height;
    result["current_block_hash"] = snapshot->block_hash.GetHex();
    return result;
}

/**
 * wallet.verifyutxoproof - Verify a single Utreexo inclusion proof.
 *
 * Accepted input forms:
 *   wallet.verifyutxoproof <txid:vout> <proof_object>
 *   wallet.verifyutxoproof <txid> <vout> <proof_object>
 *   wallet.verifyutxoproof <object_with_{txid,vout,proof|utreexo_proof}>
 *
 * Optional context binding:
 *   - Pass {"enforce_bound_context":true} to enforce utreexo_root/tip_hash
 *     from the proof bundle envelope.
 *   - Pass expected_utreexo_root / expected_tip_hash explicitly to enforce
 *     against caller-specified chain context.
 */
din::Json rpc_context_wallet_verifyutxoproof(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty()) {
        result["error"] =
            "Usage: wallet.verifyutxoproof <txid:vout> <proof_object> "
            "or wallet.verifyutxoproof <txid> <vout> <proof_object> "
            "or wallet.verifyutxoproof {txid,vout,proof|utreexo_proof} [options]";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->chainstate) {
        result["error"] = "Chainstate service not available";
        return result;
    }

    std::string txid;
    uint32_t vout = 0;
    bool has_vout = false;
    const din::Json* proof_obj = nullptr;
    size_t options_index = params.size();
    bool enforce_bound_context = false;
    std::string expected_utreexo_root;
    std::string expected_tip_hash;
    std::string bundled_utreexo_root;
    std::string bundled_tip_hash;

    if (params[0].isObject()) {
        const din::Json& envelope = params[0];
        if (envelope.isMember("txid") && envelope["txid"].isString()) {
            txid = envelope["txid"].asString();
        }
        if (envelope.isMember("vout")) {
            has_vout = ParseVoutParam(envelope["vout"], vout);
        }
        if (envelope.isMember("enforce_bound_context") && envelope["enforce_bound_context"].isBool()) {
            enforce_bound_context = envelope["enforce_bound_context"].asBool();
        }
        if (envelope.isMember("expected_utreexo_root") && envelope["expected_utreexo_root"].isString()) {
            expected_utreexo_root = envelope["expected_utreexo_root"].asString();
        }
        if (envelope.isMember("expected_tip_hash") && envelope["expected_tip_hash"].isString()) {
            expected_tip_hash = envelope["expected_tip_hash"].asString();
        }
        if (envelope.isMember("utreexo_root") && envelope["utreexo_root"].isString()) {
            bundled_utreexo_root = envelope["utreexo_root"].asString();
        }
        if (envelope.isMember("tip_hash") && envelope["tip_hash"].isString()) {
            bundled_tip_hash = envelope["tip_hash"].asString();
        }
        proof_obj = ResolveProofObject(envelope);
        options_index = 1;
    } else {
        size_t consumed = 0;
        std::string parse_error;
        if (!ParseUtxoRefParams(params, txid, vout, consumed, parse_error)) {
            result["error"] = parse_error;
            return result;
        }
        has_vout = true;
        const Json::ArrayIndex proof_idx = static_cast<Json::ArrayIndex>(consumed);
        if (params.size() <= consumed || !params[proof_idx].isObject()) {
            result["error"] =
                "Usage: wallet.verifyutxoproof <txid:vout> <proof_object> "
                "or wallet.verifyutxoproof <txid> <vout> <proof_object>";
            return result;
        }
        proof_obj = ResolveProofObject(params[proof_idx]);
        options_index = consumed + 1;
    }

    if (proof_obj && txid.empty() && proof_obj->isMember("txid") && (*proof_obj)["txid"].isString()) {
        txid = (*proof_obj)["txid"].asString();
    }
    if (proof_obj && !has_vout && proof_obj->isMember("vout")) {
        has_vout = ParseVoutParam((*proof_obj)["vout"], vout);
    }

    if (txid.empty() || !has_vout) {
        result["error"] = "Invalid proof envelope: txid and vout are required";
        return result;
    }
    if (!proof_obj || !proof_obj->isObject()) {
        result["error"] = "Invalid proof envelope: missing proof object";
        return result;
    }
    if (!IsBatchProofShape(*proof_obj)) {
        result["error"] = "Invalid proof format: expected siblings[], position, num_leaves";
        return result;
    }

    if (proof_obj->isMember("utreexo_root") && (*proof_obj)["utreexo_root"].isString()) {
        bundled_utreexo_root = (*proof_obj)["utreexo_root"].asString();
    }
    if (proof_obj->isMember("tip_hash") && (*proof_obj)["tip_hash"].isString()) {
        bundled_tip_hash = (*proof_obj)["tip_hash"].asString();
    }

    if (options_index < params.size()) {
        const Json::ArrayIndex opts_idx = static_cast<Json::ArrayIndex>(options_index);
        if (params[opts_idx].isObject()) {
            const din::Json& opts = params[opts_idx];
            if (opts.isMember("enforce_bound_context") && opts["enforce_bound_context"].isBool()) {
                enforce_bound_context = opts["enforce_bound_context"].asBool();
            }
            if (opts.isMember("expected_utreexo_root") && opts["expected_utreexo_root"].isString()) {
                expected_utreexo_root = opts["expected_utreexo_root"].asString();
            }
            if (opts.isMember("expected_tip_hash") && opts["expected_tip_hash"].isString()) {
                expected_tip_hash = opts["expected_tip_hash"].asString();
            }
        }
    }

    if (enforce_bound_context) {
        if (expected_utreexo_root.empty() && !bundled_utreexo_root.empty()) {
            expected_utreexo_root = bundled_utreexo_root;
        }
        if (expected_tip_hash.empty() && !bundled_tip_hash.empty()) {
            expected_tip_hash = bundled_tip_hash;
        }
    }

    din::Json normalized_proof;
    normalized_proof["siblings"] = (*proof_obj)["siblings"];
    normalized_proof["position"] = (*proof_obj)["position"];
    normalized_proof["num_leaves"] = (*proof_obj)["num_leaves"];

    din::Json batch_entry;
    batch_entry["txid"] = txid;
    batch_entry["vout"] = vout;
    batch_entry["proof"] = normalized_proof;

    din::Json batch_array = din::arr();
    batch_array.append(batch_entry);

    din::Json verify_params = din::arr();
    verify_params.append(batch_array);

    din::Json verify_result = din::rpc_verifyutxoproofs_batch(ctx, verify_params);
    if (verify_result.isMember("error")) {
        result["error"] = "Proof verification failed: " + ExtractRpcErrorMessage(verify_result);
        return result;
    }

    if (!verify_result.isMember("results") || !verify_result["results"].isArray() || verify_result["results"].empty()) {
        result["error"] = "Proof verification failed: missing verification results";
        return result;
    }

    const din::Json& first_result = verify_result["results"][0];
    result["txid"] = txid;
    result["vout"] = static_cast<int>(vout);
    if (first_result.isMember("valid")) {
        result["valid"] = first_result["valid"];
    } else {
        result["valid"] = false;
    }
    if (verify_result.isMember("utreexo_root")) {
        result["utreexo_root"] = verify_result["utreexo_root"];
    }
    if (first_result.isMember("error_code")) {
        result["error_code"] = first_result["error_code"];
    }
    if (first_result.isMember("error")) {
        result["error_detail"] = first_result["error"];
    }

    // Bind policy checks to the very observation that verified the proof.
    const std::string tip_hash = verify_result["block_hash"].asString();
    result["tip_height"] = verify_result["height"];
    result["tip_hash"] = verify_result["block_hash"];

    if (enforce_bound_context || !expected_utreexo_root.empty() || !expected_tip_hash.empty()) {
        result["context_enforced"] = true;
    }

    if (enforce_bound_context &&
        expected_utreexo_root.empty() &&
        expected_tip_hash.empty()) {
        result["valid"] = false;
        result["error_code"] = "missing-bound-context";
        result["error_detail"] =
            "enforce_bound_context=true requires expected_utreexo_root/expected_tip_hash "
            "or a proof bundle containing utreexo_root/tip_hash";
    } else if (result.isMember("valid") &&
               result["valid"].isBool() &&
               result["valid"].asBool()) {
        if (!expected_utreexo_root.empty()) {
            result["expected_utreexo_root"] = expected_utreexo_root;
            if (!result.isMember("utreexo_root") ||
                !result["utreexo_root"].isString() ||
                result["utreexo_root"].asString() != expected_utreexo_root) {
                result["valid"] = false;
                result["error_code"] = "utreexo-root-mismatch";
                result["error_detail"] = "Observed utreexo_root does not match expected_utreexo_root";
            }
        }

        if (result["valid"].isBool() &&
            result["valid"].asBool() &&
            !expected_tip_hash.empty()) {
            result["expected_tip_hash"] = expected_tip_hash;
            if (tip_hash.empty() || tip_hash != expected_tip_hash) {
                result["valid"] = false;
                result["error_code"] = "tip-hash-mismatch";
                result["error_detail"] = "Observed tip_hash does not match expected_tip_hash";
            }
        }
    }

    if (ctx.logger) {
        ctx.logger->debug("[wallet.verifyutxoproof] " + txid + ":" + std::to_string(vout) +
                          " valid=" + (result["valid"].asBool() ? std::string("true") : std::string("false")));
    }

    return result;
}

/**
 * wallet.validatestatelessbalance - Pilot stateless wallet balance validation
 *
 * Verifies wallet balance by generating and validating Utreexo proofs for
 * selected wallet UTXOs.
 *
 * Options (optional object as first param):
 *   {
 *     "min_confirmations": 1,
 *     "max_confirmations": 9999999,
 *     "spendable_only": true,
 *     "max_utxos": 1000,
 *     "include_details": false
 *   }
 */
din::Json rpc_context_wallet_validatestatelessbalance(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }
    // This validator reports a spendable UTXO set. A transparent-only wallet
    // has no supported postactivation signer or complete Orchard account view.
    if (RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result)) return result;

    if (!ctx.daemon->chainstate) {
        result["error"] = "Chainstate service not available";
        return result;
    }

    auto chainstate_service = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
    if (!chainstate_service) {
        result["error"] = "Failed to cast chainstate service";
        return result;
    }

    int min_confirmations = 1;
    int max_confirmations = 9999999;
    bool spendable_only = true;
    uint32_t max_utxos = 1000;
    bool include_details = false;

    if (!params.empty() && params[0].isObject()) {
        const din::Json& opts = params[0];
        if (opts.isMember("min_confirmations") && opts["min_confirmations"].isInt()) {
            min_confirmations = std::max(0, opts["min_confirmations"].asInt());
        }
        if (opts.isMember("max_confirmations") && opts["max_confirmations"].isInt()) {
            max_confirmations = std::max(min_confirmations, opts["max_confirmations"].asInt());
        }
        if (opts.isMember("spendable_only") && opts["spendable_only"].isBool()) {
            spendable_only = opts["spendable_only"].asBool();
        }
        if (opts.isMember("max_utxos") && opts["max_utxos"].isUInt()) {
            max_utxos = opts["max_utxos"].asUInt();
        }
        if (opts.isMember("include_details") && opts["include_details"].isBool()) {
            include_details = opts["include_details"].asBool();
        }
    }

    if (max_utxos == 0) {
        max_utxos = 1000;
    }

    try {
    auto wallet_use = dinero::WalletService::AcquireWalletUse(wallet_service);
    auto& mgr = wallet_use->Wallet();
    uint64_t wallet_session;
    std::string wallet_name;
    dinero::WalletManager::Balance wallet_balance;
    std::vector<dinero::WalletManager::WalletUTXO> utxos;
    {
        const auto index_use = dinero::ChainstateService::AcquireWalletIndexUse(chainstate_service);
        auto lease = mgr.AcquireDatabaseLease();
        wallet_session = lease->Session(); wallet_name = lease->WalletName();
        wallet_balance = mgr.getBalance();
        utxos = mgr.listUnspentUTXOs(min_confirmations, max_confirmations);
    }

    if (spendable_only) {
        utxos.erase(
            std::remove_if(
                utxos.begin(),
                utxos.end(),
                [](const dinero::WalletManager::WalletUTXO& utxo) {
                    return !utxo.spendable;
                }),
            utxos.end());
    }

    bool truncated = false;
    size_t selected_count = utxos.size();
    if (selected_count > max_utxos) {
        utxos.resize(max_utxos);
        selected_count = utxos.size();
        truncated = true;
    }

    uint64_t selected_una = 0;
    for (const auto& utxo : utxos) {
        if (utxo.amount_una < 0 || uint64_t(utxo.amount_una) > UINT64_MAX - selected_una)
            throw std::runtime_error("Invalid selected wallet amount");
        selected_una += uint64_t(utxo.amount_una);
    }

    din::Json proof_input = din::arr();
    for (const auto& utxo : utxos) {
        din::Json item;
        item["txid"] = utxo.txid;
        item["vout"] = utxo.vout;
        proof_input.append(item);
    }

    din::Json proof_params = din::arr();
    proof_params.append(proof_input);
    din::Json proof_batch = din::rpc_getutxoproofs_batch(ctx, proof_params);
    if (proof_batch.isMember("error")) {
        result["error"] = "Failed to generate UTXO proofs: " + ExtractRpcErrorMessage(proof_batch);
        return result;
    }

    std::unordered_map<std::string, std::string> generation_failures;
    std::unordered_map<std::string, bool> verify_valid;
    std::unordered_map<std::string, uint64_t> canonical_amounts;
    std::unordered_map<std::string, din::Json> canonical_metadata;
    std::unordered_map<std::string, std::string> verify_error_codes;
    din::Json verify_input = din::arr();
    size_t generated_count = 0;

    if (proof_batch.isMember("proofs") && proof_batch["proofs"].isArray()) {
        for (const auto& p : proof_batch["proofs"]) {
            if (!p.isObject() || !p.isMember("txid") || !p.isMember("vout")) {
                continue;
            }
            std::string txid = p["txid"].asString();
            uint32_t vout = p["vout"].asUInt();
            std::string key = MakeUtxoKey(txid, vout);

            if (p.isMember("success") && p["success"].isBool() && p["success"].asBool()) {
                if (p.isMember("proof") && p["proof"].isObject()) {
                    din::Json verify_item;
                    verify_item["txid"] = txid;
                    verify_item["vout"] = vout;
                    verify_item["proof"] = p["proof"];
                    if (!p["proof"]["amount_una"].isInt64() || p["proof"]["amount_una"].asInt64() < 0) {
                        generation_failures[key] = "invalid-canonical-amount";
                        continue;
                    }
                    canonical_amounts.emplace(key, uint64_t(p["proof"]["amount_una"].asInt64()));
                    canonical_metadata.emplace(key, p["proof"]);
                    verify_input.append(verify_item);
                    generated_count++;
                } else {
                    generation_failures[key] = "missing-proof-object";
                }
            } else {
                if (p.isMember("error_code") && p["error_code"].isString()) {
                    generation_failures[key] = p["error_code"].asString();
                } else {
                    generation_failures[key] = "proof-generation-failed";
                }
            }
        }
    }

    din::Json verify_batch;
    {
        din::Json verify_params = din::arr();
        verify_params.append(verify_input);
        verify_batch = din::rpc_verifyutxoproofs_batch(ctx, verify_params);
        if (verify_batch.isMember("error")) {
            result["error"] = "Failed to verify UTXO proofs: " + ExtractRpcErrorMessage(verify_batch);
            return result;
        }

        if (verify_batch.isMember("results") && verify_batch["results"].isArray()) {
            for (const auto& vr : verify_batch["results"]) {
                if (!vr.isObject() || !vr.isMember("txid") || !vr.isMember("vout")) {
                    continue;
                }
                std::string txid = vr["txid"].asString();
                uint32_t vout = vr["vout"].asUInt();
                std::string key = MakeUtxoKey(txid, vout);
                bool valid = vr.isMember("valid") && vr["valid"].isBool() && vr["valid"].asBool();
                verify_valid[key] = valid;
                if (!valid) {
                    if (vr.isMember("error_code") && vr["error_code"].isString()) {
                        verify_error_codes[key] = vr["error_code"].asString();
                    } else {
                        verify_error_codes[key] = "proof-invalid";
                    }
                }
            }
        }
    }

    uint64_t verified_una = 0;
    bool metadata_matches = true;
    size_t verified_valid_count = 0;
    size_t verified_invalid_count = 0;
    din::Json failure_entries = din::arr();

    for (const auto& utxo : utxos) {
        std::string key = MakeUtxoKey(utxo.txid, utxo.vout);

        auto gen_fail_it = generation_failures.find(key);
        if (gen_fail_it != generation_failures.end()) {
            verified_invalid_count++;
            if (include_details) {
                din::Json entry;
                entry["txid"] = utxo.txid;
                entry["vout"] = utxo.vout;
                entry["error_code"] = gen_fail_it->second;
                entry["stage"] = "proof-generation";
                failure_entries.append(entry);
            }
            continue;
        }

        auto valid_it = verify_valid.find(key);
        if (valid_it != verify_valid.end() && valid_it->second) {
            const auto amount = canonical_amounts.find(key);
            if (amount == canonical_amounts.end() || amount->second > UINT64_MAX - verified_una)
                throw std::runtime_error("Canonical proof amount unavailable or overflowing");
            const auto metadata = canonical_metadata.find(key);
            if (metadata == canonical_metadata.end())
                throw std::runtime_error("Canonical proof metadata unavailable");
            const auto& proved = metadata->second;
            metadata_matches = metadata_matches && amount->second == uint64_t(utxo.amount_una) &&
                proved["script_pubkey"].asString() == utxo.script_pubkey &&
                proved["created_height"].asUInt64() == utxo.height &&
                proved["coinbase"].asBool() == utxo.is_coinbase;
            verified_valid_count++;
            verified_una += amount->second;
        } else {
            verified_invalid_count++;
            if (include_details) {
                din::Json entry;
                entry["txid"] = utxo.txid;
                entry["vout"] = utxo.vout;
                entry["error_code"] =
                    (verify_error_codes.count(key) > 0) ? verify_error_codes[key] : "missing-verification-result";
                entry["stage"] = "proof-verification";
                failure_entries.append(entry);
            }
        }
    }

    // Generation and verification are distinct observations. Accept the
    // diagnostic comparison only when their complete selected tuples agree.
    // A root alone does not identify the block, even for an unchanged forest.
    const std::string proof_root = proof_batch["utreexo_root"].asString();
    const std::string verify_root = verify_batch["utreexo_root"].asString();
    const bool roots_match = !proof_root.empty() && proof_root == verify_root;
    const bool context_match = roots_match &&
        proof_batch["block_hash"] == verify_batch["block_hash"] &&
        proof_batch["height"] == verify_batch["height"];
    if (!context_match) {
        result["error"] = "Selected chain changed during balance proof validation";
        result["retryable"] = true;
        return result;
    }
    const std::string tip_hash = verify_batch["block_hash"].asString();
    const uint32_t tip_height = verify_batch["height"].asUInt();
    const std::string chain_root = verify_root;
    {
        auto lease = mgr.AcquireDatabaseLease();
        if (lease->Session() != wallet_session) {
            result["error"] = "Wallet changed during balance proof validation";
            result["retryable"] = true;
            return result;
        }
    }

    const uint64_t delta_una = (selected_una >= verified_una)
        ? (selected_una - verified_una)
        : (verified_una - selected_una);
    const bool subset_consistent = (delta_una == 0 && verified_invalid_count == 0 && metadata_matches);

    const uint64_t wallet_spendable_una = static_cast<uint64_t>(
        std::llround(wallet_balance.spendable * static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN)));

    const bool full_wallet_scope =
        spendable_only &&
        min_confirmations <= 1 &&
        max_confirmations >= 9999999 &&
        !truncated;

    bool wallet_match = true;
    if (full_wallet_scope) {
        wallet_match = (wallet_spendable_una == selected_una);
    }

    const bool pilot_pass = subset_consistent && roots_match && (!full_wallet_scope || wallet_match);

    result["wallet"] = wallet_name;
    result["mode"] = "stateless-wallet-pilot";
    result["scope"] = "selected-wallet-rows";
    result["pilot_pass"] = pilot_pass;
    result["tip_height"] = tip_height;
    result["tip_hash"] = tip_hash;
    if (!chain_root.empty()) {
        result["utreexo_root"] = chain_root;
    }

    result["options"]["min_confirmations"] = min_confirmations;
    result["options"]["max_confirmations"] = max_confirmations;
    result["options"]["spendable_only"] = spendable_only;
    result["options"]["max_utxos"] = max_utxos;
    result["options"]["include_details"] = include_details;

    result["summary"]["selected_utxos"] = static_cast<Json::UInt64>(selected_count);
    result["summary"]["truncated"] = truncated;
    result["summary"]["subset_consistent"] = subset_consistent;
    result["summary"]["canonical_metadata_match"] = metadata_matches;
    result["summary"]["full_wallet_scope"] = full_wallet_scope;
    if (full_wallet_scope) {
        result["summary"]["wallet_spendable_match"] = wallet_match;
    }

    result["proofs"]["requested"] = static_cast<Json::UInt64>(selected_count);
    result["proofs"]["generated"] = static_cast<Json::UInt64>(generated_count);
    result["proofs"]["generation_failed"] = static_cast<Json::UInt64>(generation_failures.size());
    result["proofs"]["verified_valid"] = static_cast<Json::UInt64>(verified_valid_count);
    result["proofs"]["verified_invalid"] = static_cast<Json::UInt64>(verified_invalid_count);
    if (proof_batch.isMember("generation_time_ms")) {
        result["proofs"]["generation_time_ms"] = proof_batch["generation_time_ms"];
    }
    if (verify_batch.isMember("verification_time_ms")) {
        result["proofs"]["verification_time_ms"] = verify_batch["verification_time_ms"];
    }

    result["balances"]["selected_una"] = static_cast<Json::UInt64>(selected_una);
    result["balances"]["selected_din"] = static_cast<double>(selected_una) /
        static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN);
    result["balances"]["verified_una"] = static_cast<Json::UInt64>(verified_una);
    result["balances"]["verified_din"] = static_cast<double>(verified_una) /
        static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN);
    result["balances"]["delta_una"] = static_cast<Json::UInt64>(delta_una);
    result["balances"]["delta_din"] = static_cast<double>(delta_una) /
        static_cast<double>(dinero::ConsensusSubsidy::UNA_PER_DIN);
    result["balances"]["wallet_spendable_una"] = static_cast<Json::UInt64>(wallet_spendable_una);
    result["balances"]["wallet_spendable_din"] = wallet_balance.spendable;

    result["context"]["root_match"] = roots_match;
    result["context"]["selected_tuple_match"] = context_match;
    if (!proof_root.empty()) {
        result["context"]["proof_root"] = proof_root;
    }
    if (!verify_root.empty()) {
        result["context"]["verify_root"] = verify_root;
    }
    if (!chain_root.empty()) {
        result["context"]["chain_root"] = chain_root;
    }

    if (include_details) {
        result["failures"] = failure_entries;
    }

    if (ctx.logger) {
        ctx.logger->info("[wallet.validatestatelessbalance] wallet=" + wallet_name +
                         " selected_utxos=" + std::to_string(selected_count) +
                         " valid=" + std::to_string(verified_valid_count) +
                         " invalid=" + std::to_string(verified_invalid_count) +
                         " pilot_pass=" + std::string(pilot_pass ? "true" : "false"));
    }

    } catch (const std::exception& e) {
        result = din::obj();
        result["error"] = std::string("Balance proof validation failed: ") + e.what();
    }
    return result;
}

/**
 * wallet.listtransactions - List transaction history
 */
din::Json rpc_context_wallet_listtransactions(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) return result;
        int limit = 100;
        int offset = 0;
        int min_conf = -1;
        std::string address_filter;
        std::string type_filter = "all";

        if (params.isObject()) {
            // Object params: {"count": N, "offset": M, "type": "all|payments|mined|sent|received"}
            if (params.isMember("count") && params["count"].isInt())
                limit = params["count"].asInt();
            if (params.isMember("limit") && params["limit"].isInt())
                limit = params["limit"].asInt();
            if (params.isMember("offset") && params["offset"].isInt())
                offset = params["offset"].asInt();
            if (params.isMember("minconf") && params["minconf"].isInt())
                min_conf = params["minconf"].asInt();
            if (params.isMember("min_conf") && params["min_conf"].isInt())
                min_conf = params["min_conf"].asInt();
            if (params.isMember("address") && params["address"].is<std::string>())
                address_filter = params["address"].as<std::string>();

            if (params.isMember("type")) {
                if (!ParseWalletTxTypeFilter(params["type"], type_filter)) {
                    result["error"] = "Invalid type. Expected one of: all, payments, mined, sent, received, shield, unshield";
                    return result;
                }
            } else if (params.isMember("category")) {
                if (!ParseWalletTxTypeFilter(params["category"], type_filter)) {
                    result["error"] = "Invalid category/type. Expected one of: all, payments, mined, sent, received, shield, unshield";
                    return result;
                }
            }
        } else if (params.isArray()) {
            // Array params: [count, offset, type]
            if (params.size() >= 1 && params[0].isInt())
                limit = params[0].asInt();
            if (params.size() >= 2 && params[1].isInt())
                offset = params[1].asInt();
            if (params.size() >= 3) {
                if (!ParseWalletTxTypeFilter(params[2], type_filter)) {
                    result["error"] = "Invalid type. Expected one of: all, payments, mined, sent, received, shield, unshield";
                    return result;
                }
            }
        }

        limit = std::max(1, std::min(limit, 5000));
        offset = std::max(0, offset);
        min_conf = std::max(-1, min_conf);

        // Fetch in bounded chunks and apply filters locally so offset applies
        // to filtered results, not raw history rows.
        const int target = offset + limit;
        const int fetch_chunk = std::max(200, limit * 3);
        int fetch_offset = 0;
        int scanned_rows = 0;
        constexpr int kMaxScanRows = 200000;

        std::vector<dinero::WalletManager::TransactionInfo> filtered_txs;
        while (static_cast<int>(filtered_txs.size()) < target && scanned_rows < kMaxScanRows) {
            auto batch = wallet_service->get().getTransactionHistory(fetch_chunk, fetch_offset, type_filter == "payments");
            if (batch.empty()) {
                break;
            }

            fetch_offset += static_cast<int>(batch.size());
            scanned_rows += static_cast<int>(batch.size());

            for (const auto& tx : batch) {
                const std::string normalized_type = NormalizeWalletTxType(tx);
                if (type_filter == "payments" ? normalized_type == "mined"
                                              : type_filter != "all" && normalized_type != type_filter) {
                    continue;
                }
                if (!address_filter.empty() && tx.address != address_filter) {
                    continue;
                }
                if (min_conf >= 0 && tx.confirmations < min_conf) {
                    continue;
                }
                filtered_txs.push_back(tx);
                if (static_cast<int>(filtered_txs.size()) >= target) {
                    break;
                }
            }

            if (static_cast<int>(batch.size()) < fetch_chunk) {
                break;  // Reached end of history
            }
        }

        din::Json tx_array = din::arr();

        const int end = std::min(static_cast<int>(filtered_txs.size()), target);
        for (int i = offset; i < end; ++i) {
            const auto& tx = filtered_txs[i];
            din::Json tx_obj;
            tx_obj["txid"] = tx.txid;
            tx_obj["address"] = tx.address;
            tx_obj["amount"] = tx.amount;
            tx_obj["confirmations"] = tx.confirmations;
            tx_obj["category"] = tx.category;
            tx_obj["type"] = NormalizeWalletTxType(tx);
            tx_obj["time"] = static_cast<double>(tx.time);
            tx_obj["label"] = tx.label;
            tx_obj["is_coinbase"] = tx.is_coinbase;
            tx_obj["height"] = tx.height;
            PopulateWalletHistoryMetadata(tx_obj, tx);
            tx_array.append(tx_obj);
        }

        if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) {
            // A selected-chain advance during history pagination must never
            // leave stale transaction amounts in the response.
            return result;
        }
        result = tx_array;
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to list transactions: ") + e.what();
    }

    return result;
}

/**
 * WalletGetPrevoutInfo - Helper to lookup previous output information
 *
 * Searches for a specific output from a previous transaction.
 * Tries multiple sources in order of efficiency:
 * 1. Block scan (currently the only method, but safe and reliable)
 *
 * @param chain_db Blockchain database
 * @param current_height Current chain height for search bounds
 * @param prev_txid Transaction ID of the previous transaction
 * @param vout Output index within the previous transaction
 * @param out_value [OUT] Value of the output in una (una)
 * @param out_script [OUT] scriptPubKey of the output
 * @return true if prevout was found, false otherwise
 */
bool WalletGetPrevoutInfo(
    dinero::ChainstateService* chainstate,
    dinero::ChainDB* chain_db,
    dinero::BlockStorage* block_storage,
    uint32_t current_height,
    const uint256& prev_txid,
    uint32_t vout,
    int64_t& out_value,
    std::vector<uint8_t>& out_script)
{
    if (chainstate) {
        // Through the transaction index, with the reader that knows every
        // transaction format (as blockchain.gettransaction does). The walk
        // below reads each block as a historical block and skips the ones
        // that do not read, so a coin created in a block that holds an
        // Orchard transaction was never found.
        const auto made = chainstate->getTransactionInclusion(prev_txid);
        if (!made.ok()) return false;
        if (made->body.IsOrchard()) {
#if DINERO_WALLET_RAW_ORCHARD
            const auto& outputs = made->body.Orchard().Outputs();
            if (vout >= outputs.size()) return false;
            out_value = static_cast<int64_t>(outputs[vout].amount_una);
            out_script = outputs[vout].script_pub_key;
            return true;
#else
            return false;  // a build without Orchard cannot read its outputs
#endif
        }
        const auto& tx = made->body.Historical();
        if (vout >= tx.vout.size()) return false;
        out_value = tx.vout[vout].value.GetInt64();
        out_script = tx.vout[vout].scriptPubKey;
        return true;
    }
    // Without a chainstate service (tools, some tests): walk the chain.
    for (int32_t height = current_height; height >= 0; --height) {
        std::string block_hash_str = dinero::storage::GetBlockHash(chain_db, height);
        if (block_hash_str.empty()) continue;

        uint256 block_hash = uint256::FromHexUnsafe(block_hash_str);
        auto block_result = ReadWalletRpcBlock(
            chainstate,
            chain_db,
            block_storage,
            block_hash);
        if (block_result.status() != dinero::Status::Ok) continue;

        const dinero::Block& block = block_result.value();

        // Check each transaction in the block
        for (const auto& tx : block.vtx) {
            if (tx.GetTxid().AsUint256() == prev_txid) {
                // Found the transaction, now get the specific output
                if (vout >= tx.vout.size()) {
                    // Invalid vout index
                    return false;
                }

                out_value = tx.vout[vout].value.GetInt64();  // Phase M.6.2
                out_script = tx.vout[vout].scriptPubKey;
                return true;
            }
        }
    }

    return false;  // Transaction not found
}

/**
 * The chain part of wallet.gettransaction: block, inputs, outputs and fee of a
 * confirmed transaction. The transaction is found through the transaction
 * index with the reader that knows every transaction format. The walk that
 * follows reads each block as a historical block and skips the ones that do
 * not read, so on its own it never found a transaction in a block that holds
 * an Orchard transaction.
 */
void AddWalletTransactionChainDetail(const ExecutionContext& ctx, const std::string& txid, din::Json& result) {
    if (!ctx.daemon || !ctx.daemon->chainstate) return;
    auto chainstate = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
    if (!chainstate) return;
    auto* chain_db = chainstate->GetChainDB();
    if (!chain_db) return;

    uint32_t current_height = chainstate->getBlockHeight();
    uint256 target_txid = uint256::FromHexUnsafe(txid);
    bool found_in_chain = false;

    const auto render = [&](const dinero::Transaction& tx, const uint256& block_hash, int32_t height) {

        // Add detailed breakdown
        result["blockhash"] = block_hash.GetHex();
        result["blockheight"] = static_cast<int>(height);

        // Input breakdown
        din::Json inputs_array = din::arr();
        int64_t total_input = 0;
        for (const auto& input : tx.vin) {
            din::Json input_obj;
            input_obj["txid"] = input.prevout.txid.AsUint256().GetHex();
            input_obj["vout"] = static_cast<int>(input.prevout.vout);

            // Lookup prevout amount (if not coinbase)
            if (!tx.IsCoinbase()) {
                int64_t prevout_value = 0;
                std::vector<uint8_t> prevout_script;

                if (WalletGetPrevoutInfo(
                        chainstate.get(),
                        chain_db,
                        ctx.daemon ? ctx.daemon->block_storage.get() : nullptr,
                        current_height,
                        input.prevout.txid.AsUint256(),
                        input.prevout.vout,
                        prevout_value,
                        prevout_script)) {
                    input_obj["value"] = static_cast<double>(prevout_value) / 1e8;
                    total_input += prevout_value;
                }
            }

            inputs_array.append(input_obj);
        }
        result["inputs"] = inputs_array;
        result["input_count"] = static_cast<int>(tx.vin.size());

        // Output breakdown
        din::Json outputs_array = din::arr();
        uint64_t total_output = 0;
        bool has_confidential_outputs = false;
        for (size_t i = 0; i < tx.vout.size(); ++i) {
            const auto& output = tx.vout[i];
            din::Json output_obj;
            output_obj["vout"] = static_cast<int>(i);
            PopulateWalletOutputDisplay(output_obj, output);
            output_obj["type"] = output.IsTaproot() ? "taproot" : (output.IsSegWitV0() ? "segwit_v0" : "legacy");
            has_confidential_outputs = has_confidential_outputs || output.is_confidential;

            // Check if this is a change output by comparing with wallet addresses
            // For now, mark as "output" - wallet could enhance this
            output_obj["category"] = "output";

            outputs_array.append(output_obj);
            if (!output.is_confidential) {
                total_output += output.value.GetUna();  // Phase M.6.2
            }
        }
        result["outputs"] = outputs_array;
        result["output_count"] = static_cast<int>(tx.vout.size());
        result["has_confidential_outputs"] = has_confidential_outputs;

        // Add fee calculation (if inputs were resolved)
        if (!tx.IsCoinbase() && total_input > 0 && !has_confidential_outputs) {
            int64_t fee = total_input - static_cast<int64_t>(total_output);
            result["fee"] = static_cast<double>(fee) / 1e8;
            result["fee_una"] = static_cast<double>(fee);
        } else if (has_confidential_outputs) {
            result["fee_hidden"] = true;
        }

    };

    const auto made = chainstate->getTransactionInclusion(target_txid);
    if (made.ok()) {
        found_in_chain = true;
        if (made->body.IsOrchard()) {
            result["blockhash"] = made->block_hash.GetHex();
            result["blockheight"] = static_cast<int>(made->height);
            result["classification"] = "orchard";
            result["hint"] = "Use blockchain.gettransaction for the inputs, outputs and fee";
        } else {
            render(made->body.Historical(), made->block_hash, static_cast<int32_t>(made->height));
        }
    }

    for (int32_t height = current_height; !found_in_chain && height >= 0 && height > static_cast<int32_t>(current_height) - 1000; --height) {
        std::string block_hash_str = dinero::storage::GetBlockHash(chain_db, height);
        if (block_hash_str.empty()) continue;

        uint256 block_hash = uint256::FromHexUnsafe(block_hash_str);
        auto block_result = ReadWalletRpcBlock(
            chainstate.get(),
            chain_db,
            ctx.daemon ? ctx.daemon->block_storage.get() : nullptr,
            block_hash);
        if (block_result.status() != dinero::Status::Ok) continue;

        for (const auto& tx : block_result.value().vtx) {
            if (tx.GetTxid().AsUint256() == target_txid) {
                found_in_chain = true;
                render(tx, block_hash, height);
                break;
            }
        }
    }

    if (!found_in_chain) {
        result["note"] = "Transaction confirmed but detailed breakdown unavailable (block may be pruned)";
    }
}

/**
 * wallet.gettransaction - Get detailed transaction breakdown
 *
 * Provides comprehensive view of a wallet transaction including:
 * - Spent UTXOs (inputs)
 * - Outputs (payment + change)
 * - Fee breakdown
 * - UTXO status (spent/change/unspent)
 *
 * This complements blockchain.gettransaction by adding wallet-specific context.
 */
din::Json rpc_context_wallet_gettransaction(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.gettransaction <txid>";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    std::string txid = params[0].as<std::string>();

    try {
        if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) return result;
        // Get transaction from wallet history
        auto txs = wallet_service->get().getTransactionHistory(10000, 0);
        bool found = false;
        dinero::WalletManager::TransactionInfo tx_info;

        for (const auto& tx : txs) {
            if (tx.txid == txid) {
                found = true;
                tx_info = tx;
                break;
            }
        }

        if (!found) {
            result["error"] = "Transaction not found in wallet";
            result["txid"] = txid;
            result["hint"] = "Use blockchain.gettransaction for chain-level lookup";
            return result;
        }

        // Build enhanced response
        result["txid"] = txid;
        result["status"] = "confirmed";
        result["confirmations"] = tx_info.confirmations;
        result["time"] = static_cast<double>(tx_info.time);
        result["is_coinbase"] = tx_info.is_coinbase;

        // Categorize transaction
        result["category"] = tx_info.category;
        result["amount"] = tx_info.amount;
        result["address"] = tx_info.address;
        result["label"] = tx_info.label;

        // Try to get detailed breakdown from blockchain
        AddWalletTransactionChainDetail(ctx, txid, result);

        if (RefuseAfterLegacyTransparentRead(ctx, wallet_service, result)) return result;
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to get transaction: ") + e.what();
    }

    return result;
}

/**
 * wallet.backup - Backup wallet to file
 */
din::Json rpc_context_wallet_backup(const ExecutionContext& ctx, const din::Json& params) {
    // Canonical backup path is identical to wallet.dumpwallet output.
    return rpc_context_wallet_dumpwallet(ctx, params);
}

/**
 * wallet.deriveaddress - Derive address from BIP84 path
 */
din::Json rpc_context_wallet_deriveaddress(const ExecutionContext& ctx, const din::Json& params) {
    (void)ctx;
    din::Json result;

    if (params.size() < 3) {
        result["error"] = "Usage: wallet.deriveaddress <account> <change> <index>";
        return result;
    }

    result["error"]["code"] = -32601;
    result["error"]["message"] = "wallet.deriveaddress is not supported by current WalletManager API";
    result["error"]["detail"] = "Use wallet.getnewaddress for allocation or wallet.deriveaddresses with descriptors";
    return result;
}

/**
 * wallet.dumpprivkey - Export private key for address
 */
din::Json rpc_context_wallet_dumpprivkey(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.dumpprivkey <address>";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    result["error"] = "Private key export is intentionally disabled for BIP86 Taproot HD wallets";
    result["reason"] = "Use mnemonic seed backup or PSBT signing with hardware wallet";
    result["design"] = "BIP39 seed is the source of truth - individual key export breaks recovery model";

    return result;
}

// ═══════════════════════════════════════════════════════════════
// PSBT Methods (Partially Signed Bitcoin Transactions)
// ═══════════════════════════════════════════════════════════════

/**
 * wallet.createfundedpsbt - Create a funded PSBT
 *
 * Params:
 *   [0] outputs: {"address": amount, ...} - Recipients
 *   [1] options: {fee_rate, change_address, ...} - Optional settings
 *
 * Returns: {psbt: "base64...", fee: amount, fee_paid_una: n, change_position: n,
 *           change_amount_una: n, change_address: "...", selected_inputs: [...]}
 */
din::Json rpc_context_wallet_createfundedpsbt(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;
    // spec Fatal §3: UTXO selection consults the assumed UTXO set; gate before
    // any wallet or chainstate access.  Note: the eventual broadcast path is
    // also gated at mempool.sendrawtransaction — this gate covers the funding
    // step itself so the unsigned PSBT is not built on untrusted state.
    if (RefuseIfSafeMode(ctx, result)) return result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    if (RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result)) return result;

    if (params.empty() || !params[0].isObject()) {
        result["error"] = "Usage: wallet.createfundedpsbt {\"address\": amount, ...} [options]";
        return result;
    }

    try {
        auto& wallet = wallet_service->get();

        // Parse outputs
        std::vector<dinero::TransactionBuilder::Recipient> recipients;
        int64_t total_amount = 0;

        const auto& outputs = params[0];
        for (auto it = outputs.begin(); it != outputs.end(); ++it) {
            std::string address = it.key().asString();
            double amount_din = (*it).asDouble();
            int64_t amount_sat = static_cast<int64_t>(amount_din * 1e8);

            recipients.push_back({address, amount_sat});
            total_amount += amount_sat;
        }

        // Parse options
        dinero::TransactionBuilder::BuildOptions options;
        if (params.size() >= 2 && params[1].isObject()) {
            const auto& opts = params[1];
            if (opts.isMember("fee_rate")) options.fee_rate = opts["fee_rate"].asDouble();
            if (opts.isMember("change_address")) options.change_address = opts["change_address"].asString();
            if (opts.isMember("subtract_fee")) options.subtract_fee_from_amount = opts["subtract_fee"].asBool();
        }

        // Get chainstate for UTXO access
        auto chainstate_service = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (!chainstate_service || !chainstate_service->utxoIndex()) {
            result["error"] = "UTXO index not available";
            return result;
        }

        // Build transaction preview
        dinero::TransactionBuilder builder(chainstate_service->utxoIndex());
        auto build_result = builder.PreviewTransaction(recipients, options);

        if (!build_result.success) {
            result["error"] = build_result.error;
            return result;
        }

        // Create PSBT from unsigned transaction
        dinero::PSBT psbt;
        psbt.tx = build_result.transaction;
        psbt.inputs.resize(build_result.transaction.vin.size());
        psbt.outputs.resize(build_result.transaction.vout.size());

        // Fill in witness UTXO data for each input
        for (size_t i = 0; i < build_result.selected_utxos.size(); ++i) {
            const auto& utxo = build_result.selected_utxos[i];
            psbt.inputs[i].witness_utxo_amount = utxo.value.GetUna();  // Phase M.6.2
            psbt.inputs[i].witness_utxo_script = utxo.spk;
        }

        // Serialize to base64
        result["psbt"] = psbt.ToBase64();
        result["fee"] = static_cast<double>(build_result.fee) / 1e8;
        result["fee_paid_una"] = static_cast<int64_t>(build_result.fee);
        result["change_amount_una"] = static_cast<int64_t>(build_result.change_amount);
        result["change_position"] = build_result.change_amount > 0 ?
            static_cast<int>(build_result.transaction.vout.size() - 1) : -1;
        if (build_result.change_amount > 0 && !build_result.change_address.empty()) {
            result["change_address"] = build_result.change_address;
        }

        Json::Value inputs_arr(Json::arrayValue);
        for (const auto& utxo : build_result.selected_utxos) {
            Json::Value input_obj(Json::objectValue);
            input_obj["txid"] = utxo.txid.GetHex();
            input_obj["vout"] = utxo.vout;
            input_obj["amount_una"] = static_cast<Json::Int64>(utxo.value.GetUna());
            if (!utxo.path.empty()) {
                input_obj["path"] = utxo.path;
            }
            inputs_arr.append(input_obj);
        }
        result["selected_inputs"] = inputs_arr;

        if (ctx.logger) {
            ctx.logger->info("[wallet.createfundedpsbt] Created PSBT with " +
                std::to_string(recipients.size()) + " outputs, fee: " +
                std::to_string(build_result.fee) + " sat");
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to create PSBT: ") + e.what();
    }

    return result;
}

/**
 * wallet.processpsbt (signpsbt) - Sign a PSBT with wallet keys
 *
 * Params:
 *   [0] psbt: "base64..." - PSBT to sign
 *   [1] sign: bool - Whether to sign (default: true)
 *   [2] sighash_type: string - Sighash type (default: "ALL")
 *
 * Returns: {psbt: "base64...", complete: bool}
 */
din::Json rpc_context_wallet_processpsbt(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.processpsbt \"psbt_base64\" [sign=true] [sighash_type]";
        return result;
    }

    try {
        std::string psbt_base64 = params[0].as<std::string>();
        bool do_sign = params.size() < 2 || params[1].asBool();
        if (do_sign && RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result)) return result;

        // Decode PSBT
        dinero::PSBT psbt = dinero::PSBT::FromBase64(psbt_base64);
        if (!psbt.IsValid()) {
            result["error"] = "Invalid PSBT: " + psbt.GetError();
            return result;
        }

        if (do_sign) {
            auto& wallet = wallet_service->get();

            // Sign each input where we have the key
            size_t signed_count = 0;
            for (size_t i = 0; i < psbt.inputs.size(); ++i) {
                // Get the scriptPubKey for this input from the witness UTXO script
                // ⚠️ OWNERSHIP LOGIC - Uses scriptPubKey (consensus data), NOT address
                const auto& script = psbt.inputs[i].witness_utxo_script;
                if (script.size() >= 22 && script[0] == 0x00 && script[1] == 0x14) {
                    // P2WPKH - convert scriptPubKey to hex for wallet lookup
                    std::stringstream ss;
                    for (uint8_t byte : script) {
                        ss << std::hex << std::setw(2) << std::setfill('0') << (int)byte;
                    }
                    std::string script_pubkey_hex = ss.str();

                    // Try to get private key from wallet BY SCRIPTPUBKEY (not address)
                    auto privkey = wallet.deriveKeyForScriptPubKey(script_pubkey_hex);
                    if (privkey.has_value() && privkey->size() == 32) {
                        if (psbt.Sign(privkey.value(), i)) {
                            signed_count++;
                        }
                    }
                }
            }

            if (ctx.logger) {
                ctx.logger->info("[wallet.processpsbt] Signed " +
                    std::to_string(signed_count) + "/" +
                    std::to_string(psbt.inputs.size()) + " inputs");
            }
        }

        result["psbt"] = psbt.ToBase64();
        result["complete"] = psbt.IsComplete();

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to process PSBT: ") + e.what();
    }

    return result;
}

/**
 * wallet.finalizepsbt - Finalize a PSBT for broadcasting
 *
 * Params:
 *   [0] psbt: "base64..." - Signed PSBT to finalize
 *   [1] extract: bool - Whether to extract final tx (default: true)
 *
 * Returns: {psbt: "base64...", hex: "tx_hex...", complete: bool}
 */
din::Json rpc_context_wallet_finalizepsbt(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.finalizepsbt \"psbt_base64\" [extract=true]";
        return result;
    }

    try {
        std::string psbt_base64 = params[0].as<std::string>();
        bool extract = params.size() < 2 || params[1].asBool();

        // Decode PSBT
        dinero::PSBT psbt = dinero::PSBT::FromBase64(psbt_base64);
        if (!psbt.IsValid()) {
            result["error"] = "Invalid PSBT: " + psbt.GetError();
            return result;
        }

        // Finalize
        bool success = psbt.Finalize();
        result["complete"] = success;
        result["psbt"] = psbt.ToBase64();

        if (success && extract) {
            // Extract final transaction
            dinero::Transaction final_tx = psbt.ExtractTransaction();
            std::vector<uint8_t> tx_bytes = final_tx.Serialize();

            // Convert to hex
            std::ostringstream oss;
            for (uint8_t byte : tx_bytes) {
                oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(byte);
            }
            result["hex"] = oss.str();
        }

        if (ctx.logger) {
            ctx.logger->info("[wallet.finalizepsbt] Finalized: " +
                std::string(success ? "complete" : "incomplete"));
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to finalize PSBT: ") + e.what();
    }

    return result;
}

/**
 * wallet.combinepsbt - Combine multiple PSBTs
 *
 * Params:
 *   [0] psbts: ["base64...", ...] - Array of PSBTs to combine
 *
 * Returns: {psbt: "base64..."}
 */
din::Json rpc_context_wallet_combinepsbt(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].isArray() || params[0].size() < 2) {
        result["error"] = "Usage: wallet.combinepsbt [\"psbt1\", \"psbt2\", ...]";
        return result;
    }

    try {
        const auto& psbt_array = params[0];

        // Start with the first PSBT
        dinero::PSBT combined = dinero::PSBT::FromBase64(psbt_array[static_cast<Json::ArrayIndex>(0)].asString());
        if (!combined.IsValid()) {
            result["error"] = "Invalid first PSBT: " + combined.GetError();
            return result;
        }

        // Combine remaining PSBTs
        for (Json::ArrayIndex i = 1; i < psbt_array.size(); ++i) {
            dinero::PSBT other = dinero::PSBT::FromBase64(psbt_array[i].asString());
            if (!other.IsValid()) {
                result["error"] = "Invalid PSBT at index " + std::to_string(i) + ": " + other.GetError();
                return result;
            }

            if (!combined.Combine(other)) {
                result["error"] = "Failed to combine PSBT at index " + std::to_string(i);
                return result;
            }
        }

        result["psbt"] = combined.ToBase64();

        if (ctx.logger) {
            ctx.logger->info("[wallet.combinepsbt] Combined " +
                std::to_string(psbt_array.size()) + " PSBTs");
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to combine PSBTs: ") + e.what();
    }

    return result;
}

// ═══════════════════════════════════════════════════════════════
// Transaction Methods
// ═══════════════════════════════════════════════════════════════

/**
 * wallet.createrawtransaction - Create an unsigned raw transaction
 *
 * Params:
 *   [0] inputs: [{"txid": "...", "vout": n}, ...]
 *   [1] outputs: {"address": amount, ...} or [{"address": amount}, {"data": "hex"}]
 *   [2] locktime: int (optional)
 *
 * Returns: hex-encoded unsigned transaction
 */
din::Json rpc_context_wallet_createrawtransaction(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.size() < 2) {
        result["error"] = "Usage: wallet.createrawtransaction [{\"txid\":\"...\",\"vout\":n},...] {\"address\":amount,...} [locktime]";
        return result;
    }

    try {
        // Parse inputs
        const auto& inputs_json = params[0];
        const auto& outputs_json = params[1];

        dinero::Transaction tx;
        tx.version = 2;
        tx.lockTime = (params.size() >= 3) ? params[2].asUInt() : 0;

        // Process inputs
        for (Json::ArrayIndex i = 0; i < inputs_json.size(); ++i) {
            const auto& inp = inputs_json[i];
            dinero::TxInput input;
            input.prevout.txid = dinero::TxId(uint256::FromHexUnsafe(inp["txid"].asString()));  // RPC→Consensus: hex to TxId
            input.prevout.vout = inp["vout"].asUInt();
            input.sequence = inp.isMember("sequence") ? inp["sequence"].asUInt() : 0xfffffffe;
            tx.vin.push_back(input);
        }

        auto append_output = [&](const std::vector<uint8_t>& script, uint64_t amount_sat) {
            dinero::TxOutput output;
            output.value = dinero::AmountUna::Una(amount_sat);  // Phase M.6.2
            output.scriptPubKey = script;
            tx.vout.push_back(output);
        };

        // Process outputs
        if (outputs_json.isArray()) {
            for (Json::ArrayIndex i = 0; i < outputs_json.size(); ++i) {
                const auto& output_obj = outputs_json[i];
                if (!output_obj.isObject() || output_obj.empty()) {
                    result["error"] = "Invalid output entry";
                    return result;
                }

                if (output_obj.isMember("data")) {
                    auto data_script = dinero::TransactionSerializer::FromHex(output_obj["data"].asString());
                    if (data_script.empty() && !output_obj["data"].asString().empty()) {
                        result["error"] = "Invalid data hex in output entry";
                        return result;
                    }
                    append_output(data_script, 0);
                    continue;
                }

                if (output_obj.isMember("scriptPubKey")) {
                    const auto script_hex = output_obj["scriptPubKey"].asString();
                    auto script = dinero::TransactionSerializer::FromHex(script_hex);
                    if (script.empty()) {
                        result["error"] = "Invalid scriptPubKey hex";
                        return result;
                    }
                    double amount_din = output_obj.get("amount", 0.0).asDouble();
                    uint64_t amount_sat = static_cast<uint64_t>(amount_din * 1e8);
                    append_output(script, amount_sat);
                    continue;
                }

                for (auto it = output_obj.begin(); it != output_obj.end(); ++it) {
                    std::string address = it.key().asString();
                    double amount_din = (*it).asDouble();
                    uint64_t amount_sat = static_cast<uint64_t>(amount_din * 1e8);

                    auto script = dinero::TransactionBuilder::AddressToScriptPubKey(address);
                    if (script.empty()) {
                        result["error"] = "Invalid address: " + address;
                        return result;
                    }
                    append_output(script, amount_sat);
                }
            }
        } else {
            for (auto it = outputs_json.begin(); it != outputs_json.end(); ++it) {
                std::string address = it.key().asString();
                double amount_din = (*it).asDouble();
                uint64_t amount_sat = static_cast<uint64_t>(amount_din * 1e8);

                // Convert address to scriptPubKey
                auto script = dinero::TransactionBuilder::AddressToScriptPubKey(address);
                if (script.empty()) {
                    result["error"] = "Invalid address: " + address;
                    return result;
                }

                append_output(script, amount_sat);
            }
        }

        // Serialize to hex
        result["hex"] = tx.SerializeHex(false);  // No witness for unsigned

        if (ctx.logger) {
            ctx.logger->debug("[wallet.createrawtransaction] Created tx with " +
                std::to_string(tx.vin.size()) + " inputs, " +
                std::to_string(tx.vout.size()) + " outputs");
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to create transaction: ") + e.what();
    }

    return result;
}

/**
 * wallet.signrawtransaction - Sign a raw transaction with wallet keys
 *
 * Params:
 *   [0] hex: raw transaction hex
 *   [1] prevtxs: [{"txid":..., "vout":n, "scriptPubKey":..., "amount":...}] (optional)
 *   [2] privkeys: ["key1", ...] (optional, uses wallet keys if not provided)
 *
 * Returns: {hex: "signed_tx", complete: bool}
 */
din::Json rpc_context_wallet_signrawtransaction(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.signrawtransaction \"hex\" [prevtxs] [privkeys]";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        if (RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result)) return result;
        std::string tx_hex = params[0].asString();

        // Deserialize transaction
        dinero::Transaction tx;
        if (!dinero::TransactionSerializer::Deserialize(tx, tx_hex)) {
            result["error"] = "Failed to decode transaction";
            return result;
        }

        // Get prevtxs info if provided
        std::map<std::string, std::pair<uint64_t, std::vector<uint8_t>>> prevouts;  // outpoint -> (amount, script)
        if (params.size() >= 2 && params[1].isArray()) {
            const auto& prevtxs = params[1];
            for (Json::ArrayIndex i = 0; i < prevtxs.size(); ++i) {
                const auto& prev = prevtxs[i];
                std::string outpoint = prev["txid"].asString() + ":" + std::to_string(prev["vout"].asUInt());
                // A witness signs the exact previous value. Preserve zero-value prevouts.
                uint64_t amount = 0;
                const auto& value = prev["amount"];
                if (!value.isNull() && !(value.isNumeric() && value.asDouble() == 0.0)) {
                    std::string error;
                    if (!dinero::rpc::ParseDinAmountToUna(value, amount, error))
                        throw std::invalid_argument("Invalid previous output amount: " + error);
                }
                auto script = dinero::TransactionSerializer::FromHex(prev["scriptPubKey"].asString());
                prevouts[outpoint] = {amount, script};
            }
        }

        auto& wallet = wallet_service->get();
        auto chainstate = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);

        std::vector<dinero::CanonicalWalletUTXO> input_utxos(tx.vin.size());
        std::vector<std::optional<dinero::SigningKey>> input_private_keys(tx.vin.size());
        std::vector<bool> have_prevout(tx.vin.size(), false);
        std::vector<bool> had_witness(tx.vin.size(), false);
        size_t signed_count = 0;

        // Gather prevout metadata for all inputs first.
        for (size_t i = 0; i < tx.vin.size(); ++i) {
            const auto& input = tx.vin[i];
            std::string outpoint = input.prevout.txid.AsUint256().GetHex() + ":" + std::to_string(input.prevout.vout);

            uint64_t amount = 0;
            std::vector<uint8_t> script;

            if (prevouts.count(outpoint)) {
                amount = prevouts[outpoint].first;
                script = prevouts[outpoint].second;
            } else if (chainstate && chainstate->utxoIndex()) {
                auto utxo = chainstate->utxoIndex()->GetUTXO(input.prevout.txid, input.prevout.vout);
                if (utxo.has_value()) {
                    amount = utxo->value.GetUna();  // Phase M.6.2
                    script = utxo->spk;
                    input_utxos[i].is_confidential = utxo->is_confidential;
                    input_utxos[i].commitment = utxo->commitment;
                }
            }

            if (script.empty()) {
                continue;
            }

            auto& wallet_utxo = input_utxos[i];
            wallet_utxo.txid = input.prevout.txid.AsUint256();  // Phase M.4: Unwrap TxId to uint256
            wallet_utxo.vout = input.prevout.vout;
            wallet_utxo.value = dinero::AmountUna::Una(amount);  // Phase M.6.2
            wallet_utxo.spk = script;
            wallet_utxo.is_coinbase = false;
            wallet_utxo.height = 0;

            have_prevout[i] = true;
        }

        // Chain/index reads above finish before acquiring the wallet owner.
        // Keep one selected session and its unlock authorization through all
        // key resolution and signing, then release before consensus/chain reads.
        auto signing_lease=wallet.AcquireDatabaseLease();
        if(!signing_lease->Database() ||
           (!ctx.walletName.empty() && signing_lease->WalletName()!=ctx.walletName))
            throw std::runtime_error("Selected wallet does not match signing request");
        std::unique_ptr<dinero::WalletManager::RecoverySeed> signing_owner;
        for(size_t i=0;i<tx.vin.size();++i) {
            if(have_prevout[i] && tx.vin[i].witness.empty()) {
                signing_owner=signing_lease->CopyRecoverySeed(signing_lease->Session());break;
            }
        }
        for(size_t i=0;i<tx.vin.size();++i) {
            if(!have_prevout[i])continue;
            auto& coin=input_utxos[i];
            had_witness[i]=!tx.vin[i].witness.empty();
            if(had_witness[i]){++signed_count;continue;}
            const auto script_hex=dinero::TransactionSerializer::ToHex(coin.spk);
            auto key=signing_lease->ResolveSigningKey(script_hex,*signing_owner);
            if(!key || key->secret.size()!=32)continue;
            // Use recorded origin metadata for canonical keys only. Historical
            // imports have no HD origin and must never be assigned one here.
            if(key->policy==dinero::SigningKeyPolicy::TaprootCanonical) {
                auto path=wallet.getDerivationPath(script_hex);
                if(!path)path=wallet.getWatchScriptPath(coin.spk);
                if(path)coin.path=*path;
            }
            input_private_keys[i]=std::move(*key);
        }

        const bool have_all_prevouts = std::all_of(
            have_prevout.begin(),
            have_prevout.end(),
            [](bool present) { return present; });

        // Phase 10 Commit 2: lazy WalletKeyProvider for P2MR inputs. Opened
        // exactly once across all inputs in the tx (lives until the loop
        // finishes, then destructor scrubs the master key). No-op for
        // plain taproot-only txs — cheap to keep inert.
        std::unique_ptr<dinero::wallet::V7P2MRStore> p2mr_store;
        std::unique_ptr<dinero::wallet::WalletKeyProvider> p2mr_provider;
        auto ensure_p2mr_provider = [&]() -> dinero::wallet::WalletKeyProvider* {
            if (p2mr_provider) return p2mr_provider.get();
            auto master_opt = wallet.GetV7PqMasterKey();
            if (!master_opt) return nullptr;
            const std::string store_path = wallet.GetV7P2MRStorePath();
            if (store_path.empty()) return nullptr;
            p2mr_store = std::make_unique<dinero::wallet::V7P2MRStore>();
            if (p2mr_store->Open(store_path) != dinero::wallet::V7P2MRStore::OpenResult::Ok) {
                p2mr_store.reset();
                return nullptr;
            }
            dinero::wallet::WalletKeyProvider::Config cfg;
            cfg.p2mr_store = p2mr_store.get();
            cfg.wallet_id  = 1;  // single-wallet today, matches v7 RPC handlers
            std::memcpy(cfg.master_key.data(), master_opt->data(), cfg.master_key.size());
            OPENSSL_cleanse(const_cast<uint8_t*>(master_opt->data()), master_opt->size());
            p2mr_provider = std::make_unique<dinero::wallet::WalletKeyProvider>(std::move(cfg));
            return p2mr_provider.get();
        };

        // Sign the wallet-owned inputs we have enough metadata for.
        for (size_t i = 0; i < tx.vin.size(); ++i) {
            const auto& utxo = input_utxos[i];
            if (had_witness[i]) {
                continue;
            }
            const bool is_p2mr = have_prevout[i] &&
                dinero::consensus::pq::IsP2MRScript(utxo.spk);

            // P2MR inputs take a dedicated branch — no ECDSA private key is
            // needed (the PQ seed is resolved inside WalletKeyProvider by
            // merkle-root lookup). BIP-341 sighash is computed over the
            // full input set, same as consensus ValidateP2MRSpend.
            if (is_p2mr) {
                if (!have_all_prevouts) {
                    continue;
                }
                auto* provider = ensure_p2mr_provider();
                if (!provider) {
                    continue;  // wallet locked or store unavailable
                }

                dinero::consensus::ScriptExecutionContext sctx(
                    &tx, static_cast<uint32_t>(i),
                    utxo.value.GetUna(), /*flags=*/0);
                sctx.all_amounts.reserve(input_utxos.size());
                sctx.all_scriptpubkeys.reserve(input_utxos.size());
                sctx.all_confidential_flags.reserve(input_utxos.size());
                sctx.all_input_commitments.reserve(input_utxos.size());
                for (const auto& u : input_utxos) {
                    sctx.all_amounts.push_back(u.value.GetUna());
                    sctx.all_scriptpubkeys.push_back(u.spk);
                    sctx.all_confidential_flags.push_back(u.is_confidential ? 1 : 0);
                    sctx.all_input_commitments.push_back(u.commitment);
                }
                std::vector<uint8_t> leaf_hash;
                std::vector<uint8_t> sighash_vec =
                    dinero::consensus::SignatureHashTaproot(sctx, /*hash_type=*/0x00, leaf_hash);
                if (sighash_vec.size() != 32) {
                    continue;
                }
                std::array<uint8_t, 32> sighash32{};
                std::memcpy(sighash32.data(), sighash_vec.data(), 32);

                std::vector<uint8_t> witness_bytes = provider->SignP2MR(utxo.spk, sighash32);
                if (witness_bytes.empty()) {
                    continue;
                }
                tx.vin[i].scriptSig.clear();
                tx.vin[i].witness.clear();
                tx.vin[i].witness.push_back(std::move(witness_bytes));
                signed_count++;
                continue;
            }

            if (!have_prevout[i] || !input_private_keys[i].has_value()) {
                continue;
            }

            bool signed_input = false;
            if (dinero::TaprootTxSigner::IsTaprootUTXO(utxo)) {
                if (!have_all_prevouts) {
                    continue;
                }
                signed_input = dinero::TaprootTxSigner::SignInputWithKey(
                    tx,
                    i,
                    input_utxos,
                    *input_private_keys[i]);
            } else {
                signed_input = input_private_keys[i]->policy==dinero::SigningKeyPolicy::Untweaked &&
                    input_private_keys[i]->script==utxo.spk && dinero::BIP143Signer::SignInput(
                    tx,i,utxo,input_private_keys[i]->secret);
            }

            if (signed_input) {
                signed_count++;
            }
        }

        p2mr_provider.reset();p2mr_store.reset();
        input_private_keys.clear();signing_owner.reset();signing_lease.reset();

        tx.DetectWitnessVersion();
        result["hex"] = tx.SerializeHex(true);

        // "complete" means every input passes the same validator used by
        // mempool and block connection. Counting witness elements would let a
        // malformed pre-populated covenant witness masquerade as complete.
        bool complete =
            have_all_prevouts && signed_count == tx.vin.size();
        if (complete) {
            std::vector<dinero::consensus::UTXOEntry> prevout_entries;
            prevout_entries.reserve(input_utxos.size());
            for (const auto& utxo : input_utxos) {
                prevout_entries.emplace_back(
                    utxo.value,
                    utxo.spk,
                    utxo.height,
                    utxo.is_coinbase,
                    utxo.is_confidential,
                    utxo.commitment);
            }
            uint32_t validation_height = 0;
            if (chainstate) {
                const uint32_t tip_height =
                    chainstate->getBlockHeight();
                validation_height =
                    tip_height == UINT32_MAX ? tip_height : tip_height + 1;
            } else {
                complete = false;
            }
            if (complete) {
                const dinero::consensus::PrecomputedTransactionData
                    precomputed(tx, prevout_entries);
                for (size_t i = 0; i < tx.vin.size(); ++i) {
                    if (dinero::consensus::ValidateSpend(
                            tx,
                            i,
                            prevout_entries[i],
                            validation_height,
                            dinero::Params(),
                            prevout_entries,
                            &precomputed) !=
                        dinero::consensus::ScriptValidationResult::OK) {
                        complete = false;
                        break;
                    }
                }
            }
        }
        result["complete"] = complete;

        if (ctx.logger) {
            ctx.logger->info("[wallet.signrawtransaction] Signed " +
                std::to_string(signed_count) + "/" + std::to_string(tx.vin.size()) + " inputs");
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to sign transaction: ") + e.what();
    }

    return result;
}

// Implemented in wallet_raw_transaction_rpc.cpp; shared by registered handlers
// and component qualification without pulling unrelated wallet operations.
din::Json rpc_context_wallet_decoderawtransaction(const ExecutionContext&, const din::Json&);
din::Json rpc_context_wallet_getrawtransaction(const ExecutionContext&, const din::Json&);

/**
 * wallet.sendrawtransaction - Submit a raw transaction to the network
 *
 * Phase 38: Routes through mempool.sendrawtransaction (wallet must not bypass mempool)
 *
 * Params:
 *   [0] hex: signed raw transaction hex
 *   [1] maxfeerate: max fee rate in una/vB (optional, default: 0.10 DIN/kvB)
 *
 * Returns: txid if accepted
 */
din::Json rpc_context_wallet_sendrawtransaction(const ExecutionContext& ctx, const din::Json& params) {
    // spec Fatal §3: gate before forwarding so the caller sees the safe-mode
    // error even though mempool.sendrawtransaction also gates internally.
    din::Json result;
    if (RefuseIfSafeMode(ctx, result)) return result;

    // This wallet-namespaced alias must not silently bypass the recovered
    // transparent-only wallet's receive/display-only scope. Generic external
    // transaction relay remains available as mempool.sendrawtransaction.
    if (ctx.daemon && ctx.daemon->wallet) {
        auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        if (wallet_service && wallet_service->hasActiveWallet() &&
            RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result)) return result;
    }

    // Phase 38: Wallet MUST route through mempool.sendrawtransaction
    // This ensures wallet doesn't bypass mempool policy validation

    // Forward to mempool.sendrawtransaction (the real implementation)
    extern din::Json rpc_context_mempool_sendrawtransaction(const ExecutionContext&, const din::Json&);
    return rpc_context_mempool_sendrawtransaction(ctx, params);
}

/**
 * wallet.recordsend - Record a send transaction in wallet history
 *
 * Called by external signers (e.g. DineroDPI) that build and broadcast
 * transactions via sendrawtransaction, which doesn't record history.
 *
 * Params (object):
 *   txid:    transaction ID (required)
 *   address: recipient address (required)
 *   amount:  amount sent in DIN (required, positive)
 *   fee:     fee in DIN (optional, default 0)
 *
 * Returns: {success: true}
 */
din::Json rpc_context_wallet_recordsend(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }
    if (RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result)) return result;

    std::string txid, address;
    double amount_din = 0.0, fee_din = 0.0;

    if (params.isObject()) {
        if (params.isMember("txid") && params["txid"].is<std::string>())
            txid = params["txid"].asString();
        if (params.isMember("address") && params["address"].is<std::string>())
            address = params["address"].asString();
        if (params.isMember("amount"))
            amount_din = params["amount"].is<double>() ? params["amount"].asDouble()
                       : (params["amount"].isInt() ? static_cast<double>(params["amount"].asInt()) : 0.0);
        if (params.isMember("fee"))
            fee_din = params["fee"].is<double>() ? params["fee"].asDouble()
                    : (params["fee"].isInt() ? static_cast<double>(params["fee"].asInt()) : 0.0);
    } else if (params.isArray() && params.size() >= 3) {
        txid = params[0].asString();
        address = params[1].asString();
        amount_din = params[2].is<double>() ? params[2].asDouble()
                   : static_cast<double>(params[2].asInt());
        if (params.size() >= 4)
            fee_din = params[3].is<double>() ? params[3].asDouble()
                    : static_cast<double>(params[3].asInt());
    }

    if (txid.empty() || address.empty() || amount_din <= 0) {
        result["error"] = "Usage: wallet.recordsend {txid, address, amount [, fee]}";
        return result;
    }

    int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // Record as negative amount (outgoing), same as wallet.sendtoaddress
    bool ok = wallet_service->get().addTransaction(
        txid, address, -(amount_din + fee_din),
        "send", false, "", now, 0);

    if (!ok) {
        result["error"] = "Failed to record send transaction";
        return result;
    }

    result["success"] = true;
    if (ctx.logger) {
        ctx.logger->info("[wallet.recordsend] Recorded send: " + txid +
                         " -> " + address + " (" + std::to_string(amount_din) + " DIN)");
    }
    return result;
}

// ═══════════════════════════════════════════════════════════════
// Import/Export Methods
// ═══════════════════════════════════════════════════════════════

/**
 * wallet.importprivkey - Import a private key into the wallet
 *
 * Params:
 *   [0] privkey: WIF-encoded private key or hex
 *   [1] label: address label (optional)
 *   [2] rescan: whether to rescan blockchain (default: true)
 *
 * Returns: {address, success}
 */
din::Json rpc_context_wallet_importprivkey(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.importprivkey \"privkey\" [label] [rescan=true]";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        if (RefuseIfLegacyTransparentAddressMutation(ctx, wallet_service, result)) return result;
        std::string privkey_str = params[0].asString();
        std::string label = params.size() >= 2 ? params[1].asString() : "";
        bool rescan = params.size() < 3 || params[2].asBool();

        auto& wallet = wallet_service->get();
        uint64_t expected_session=0;
        { auto lease=wallet.AcquireDatabaseLease(); expected_session=lease->Session(); }

        // Decode private key (WIF or hex)
        std::vector<uint8_t> privkey_bytes;
        if (privkey_str.length() == 64) {
            // Hex format
            privkey_bytes = dinero::TransactionSerializer::FromHex(privkey_str);
        } else {
            // WIF format - decode
            privkey_bytes = wallet.decodeWIF(privkey_str);
            if (privkey_bytes.empty()) {
                result["error"] = "Invalid private key format";
                return result;
            }
        }

        if (privkey_bytes.size() != 32) {
            result["error"] = "Invalid private key length";
            return result;
        }

        // Import the key
        std::string address = wallet.importPrivateKey(privkey_bytes, label, expected_session);
        if (address.empty()) {
            result["error"] = "Failed to import private key";
            return result;
        }

        result["address"] = address;
        result["success"] = true;

        if (ctx.logger) {
            ctx.logger->info("[wallet.importprivkey] Imported key for address: " + address);
        }

        result["note"] = "Imported using current Taproot address rules; older import formats require separate recovery.";

        // Optionally rescan
        if (rescan) {
            result["note"] = "Imported using current Taproot address rules; older import formats require separate recovery. Rescan recommended - use wallet.rescanblockchain";
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to import key: ") + e.what();
    }

    return result;
}

/**
 * wallet.exportseed - Export the HD wallet mnemonic seed phrase
 *
 * Params: none
 *
 * Returns an authenticated mnemonic only when the active WalletManager seed
 * was created/restored from that exact BIP39 material. Legacy raw-seed wallets
 * remain fail-closed because no equivalent mnemonic can be reconstructed.
 */
din::Json rpc_context_wallet_exportseed(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    (void)params;
    std::string recovery_error;
    auto material = wallet_service->get().loadAuthoritativeBip39Mnemonic(&recovery_error);
    if (!material.has_value()) {
        result["error"] = "Mnemonic export is unavailable: " + recovery_error;
        result["suggestion"] =
            "Stop the daemon and preserve wallets/wallet_<name>.db as the exact active identity "
            "backup. This legacy raw seed cannot be converted to BIP39. Create a mnemonic-backed "
            "wallet, verify its recovery material, and transfer funds before retiring this wallet.";
        return result;
    }

    result["mnemonic"] = material->mnemonic;
    result["authoritative"] = true;
    result["wallet_name"] = wallet_service->getCurrentWalletName();
    result["backup_acknowledged"] = material->backup_acknowledged;
    result["backup_required"] = !material->backup_acknowledged;
    result["passphrase_required"] = material->passphrase_required;
    if (material->passphrase_required) {
        result["warning"] =
            "This mnemonic does not restore the wallet without the separate BIP39 passphrase. "
            "The passphrase is intentionally not stored by Dinero.";
    }
    return result;
}

/**
 * wallet.acknowledgeseedbackup - Confirm possession of active recovery material
 *
 * Params:
 *   [0] mnemonic (required)
 *   [1] passphrase_backed_up (required true for passphrase-backed wallets)
 */
din::Json rpc_context_wallet_acknowledgeseedbackup(const ExecutionContext& ctx,
                                                   const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    std::string mnemonic;
    bool passphrase_backed_up = false;
    if (params.isArray()) {
        if (!params.empty() && params[0].is<std::string>()) {
            mnemonic = params[0].as<std::string>();
        }
        if (params.size() > 1 && params[1].isBool()) {
            passphrase_backed_up = params[1].asBool();
        }
    } else if (params.isObject()) {
        if (params.isMember("mnemonic") && params["mnemonic"].is<std::string>()) {
            mnemonic = params["mnemonic"].as<std::string>();
        }
        if (params.isMember("passphrase_backed_up") &&
            params["passphrase_backed_up"].isBool()) {
            passphrase_backed_up = params["passphrase_backed_up"].asBool();
        }
    }

    if (mnemonic.empty()) {
        result["error"] =
            "Usage: wallet.acknowledgeseedbackup {mnemonic, passphrase_backed_up?}";
        return result;
    }

    std::string recovery_error;
    const bool acknowledged = wallet_service->get().acknowledgeBip39Backup(
        mnemonic, passphrase_backed_up, &recovery_error);
    OPENSSL_cleanse(mnemonic.data(), mnemonic.size());
    if (!acknowledged) {
        result["error"] = "Backup acknowledgment failed: " + recovery_error;
        return result;
    }

    result["success"] = true;
    result["backup_acknowledged"] = true;
    result["wallet_name"] = wallet_service->getCurrentWalletName();
    return result;
}

/**
 * wallet.dumpwallet - Export all wallet keys to a file
 *
 * Params:
 *   [0] filename: output file path
 *
 * Returns: {filename, keys_exported}
 */
din::Json rpc_context_wallet_dumpwallet(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.dumpwallet \"filename\"";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        std::string filename = params[0].as<std::string>();
        auto& wallet = wallet_service->get();

        // Security check - never write over or through an existing file
        const auto target = dinero::rpc::ResolveNewFile(filename, dinero::rpc::RpcDataDir(ctx));
        if (!target) {
            result["error"] = target.error;
            return result;
        }

        std::ofstream file(target.path);
        if (!file.is_open()) {
            result["error"] = "Cannot open file for writing: " + filename;
            return result;
        }
        // The file will hold private keys: owner only, set while still empty.
        std::filesystem::permissions(target.path, std::filesystem::perms::owner_read |
                                                  std::filesystem::perms::owner_write);

        // Write header
        auto now = std::chrono::system_clock::now();
        auto time = std::chrono::system_clock::to_time_t(now);
        file << "# Wallet dump created by Dinero\n";
        file << "# * Created on " << std::ctime(&time);
        file << "# * Best block at time of backup was unknown\n";
        if (wallet.hasAuthoritativeBip39Mnemonic()) {
            file << "# * authoritative mnemonic available via wallet.exportmnemonic\n\n";
        } else {
            file << "# * WARNING: no authoritative mnemonic exists for this legacy raw-seed wallet\n";
            file << "# * This key dump is not a complete future-HD-identity backup; preserve the wallet database\n\n";
        }

        // Export all addresses with their private keys
        auto addresses = wallet.getWalletAddresses();
        int exported = 0;

        for (const auto& addr : addresses) {
            // Get scriptPubKey for this address (bridge function during migration)
            auto script_pubkey_opt = wallet.getScriptPubKeyForAddress(addr);
            if (!script_pubkey_opt) continue;

            // Derive private key using scriptPubKey (Bitcoin Core semantics)
            auto privkey = wallet.deriveKeyForScriptPubKey(*script_pubkey_opt);
            if (privkey.has_value()) {
                std::string wif = wallet.encodeWIF(privkey.value());
                auto label_opt = wallet.getAddressLabel(addr);
                file << wif << " " << addr;
                if (label_opt.has_value() && !label_opt->empty()) {
                    file << " label=" << dinero::rpc::SingleLine(*label_opt);
                }
                file << "\n";
                exported++;
            }
        }

        file << "\n# End of dump\n";
        file.close();

        result["filename"] = filename;
        result["keys_exported"] = exported;
        result["success"] = true;

        if (ctx.logger) {
            ctx.logger->info("[wallet.dumpwallet] Exported " + std::to_string(exported) + " keys to " + filename);
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to dump wallet: ") + e.what();
    }

    return result;
}

/**
 * wallet.importwallet - Import keys from a wallet dump file
 *
 * Params:
 *   [0] filename: input file path
 *
 * Returns: {keys_imported}
 */
din::Json rpc_context_wallet_importwallet(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.importwallet \"filename\"";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        if (RefuseIfLegacyTransparentAddressMutation(ctx, wallet_service, result)) return result;
        std::string filename = params[0].as<std::string>();
        auto& wallet = wallet_service->get();
        uint64_t expected_session=0;
        { auto lease=wallet.AcquireDatabaseLease(); expected_session=lease->Session(); }

        const auto source = dinero::rpc::ResolveExistingFile(filename, dinero::rpc::RpcDataDir(ctx));
        if (!source) {
            result["error"] = source.error;
            return result;
        }

        std::ifstream file(source.path);
        if (!file.is_open()) {
            result["error"] = "Cannot open file: " + filename;
            return result;
        }

        int imported = 0;
        int failed = 0;
        std::string line;

        while (std::getline(file, line)) {
            // Skip comments and empty lines
            if (line.empty() || line[0] == '#') continue;

            // Parse line: WIF address [label=...]
            std::istringstream iss(line);
            std::string wif, address;
            iss >> wif >> address;

            // Extract label if present
            std::string label;
            std::string remaining;
            if (std::getline(iss, remaining)) {
                size_t label_pos = remaining.find("label=");
                if (label_pos != std::string::npos) {
                    label = remaining.substr(label_pos + 6);
                    // Trim whitespace
                    label.erase(0, label.find_first_not_of(" \t"));
                    label.erase(label.find_last_not_of(" \t") + 1);
                }
            }

            // Decode and import
            auto privkey_bytes = wallet.decodeWIF(wif);
            if (privkey_bytes.size() == 32 && !address.empty()) {
                std::string new_addr = wallet.importPrivateKey(privkey_bytes, label, expected_session, address);
                if (!new_addr.empty()) {
                    imported++;
                } else {
                    failed++;
                }
            } else {
                failed++;
            }
        }

        file.close();

        result["keys_imported"] = imported;
        result["keys_failed"] = failed;
        result["success"] = (imported > 0);

        if (ctx.logger) {
            ctx.logger->info("[wallet.importwallet] Imported " + std::to_string(imported) +
                " keys from " + filename + " (" + std::to_string(failed) + " failed)");
        }

        if (imported > 0) {
            result["note"] = "Rescan recommended - use wallet.rescanblockchain";
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to import wallet: ") + e.what();
    }

    return result;
}

/**
 * wallet.exportcsv - Export transaction history to CSV
 *
 * Params:
 *   [0] filename: output file path
 *   [1] start_date: ISO date string (optional)
 *   [2] end_date: ISO date string (optional)
 *
 * Returns: {filename, transactions_exported}
 */
din::Json rpc_context_wallet_exportcsv(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.exportcsv \"filename\" [start_date] [end_date]";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    // A historical export must not turn an incomplete migration into a
    // plausible CSV. Check before creating a file, then again before publish.
    if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) return result;

    struct TemporaryExport {
        std::filesystem::path path;
        ~TemporaryExport() {
            if (!path.empty()) {
                std::error_code ignored;
                std::filesystem::remove(path, ignored);
            }
        }
    } temporary;
    try {
        std::string filename = params[0].as<std::string>();
        const auto wallet_name = wallet_service->getCurrentWalletName();
        auto& wallet = wallet_service->get();
        const std::string header = "Date,Type,Address,Amount,TxID,Confirmations,Label\n";
        // An earlier CSV export may be renewed; any other file is left alone.
        const auto target = dinero::rpc::ResolveNewOrSameKind(filename, dinero::rpc::RpcDataDir(ctx), header);
        if (!target) {
            result["error"] = target.error;
            return result;
        }
        std::ostringstream csv;
        csv << header;

        // Get transaction history
        auto txs = wallet.getTransactionHistory(10000, 0);  // Get up to 10k txs
        int exported = 0;

        for (const auto& tx : txs) {
            // Format timestamp
            auto time_t_val = static_cast<time_t>(tx.time);
            std::tm* tm = std::gmtime(&time_t_val);
            char date_buf[64];
            std::strftime(date_buf, sizeof(date_buf), "%Y-%m-%d %H:%M:%S UTC", tm);

            // Escape fields that might contain commas
            std::string address = tx.address;
            std::string label = tx.label;

            // Write CSV row; text inside it cannot start another one
            std::ostringstream row;
            row << date_buf << ","
                 << tx.category << ","
                 << address << ","
                 << std::fixed << std::setprecision(9) << tx.amount << ","
                 << tx.txid << ","
                 << tx.confirmations << ","
                 << label;
            csv << dinero::rpc::SingleLine(row.str()) << "\n";
            exported++;
        }
        if (wallet_service->getCurrentWalletName() != wallet_name) {
            result["error"] = "Wallet selection changed during export";
            result["error_code"] = "wallet_selection_changed";
            return result;
        }
        if (RefuseAfterLegacyTransparentRead(ctx, wallet_service, result)) return result;

        // Write next to the destination so publication is a same-volume
        // rename. The random suffix prevents concurrent exports colliding.
        auto candidate = target.path;
        candidate += ".partial-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
            "-" + std::to_string(std::random_device{}());
        if (std::filesystem::exists(candidate))
            throw std::runtime_error("Temporary export path already exists");
        temporary.path = std::move(candidate);
        {
            std::ofstream file(temporary.path, std::ios::binary | std::ios::trunc);
            if (!file.is_open()) throw std::runtime_error("Cannot open export file for writing");
            file << csv.str();
            file.close();
            if (!file) throw std::runtime_error("Failed to write export file");
        }
        if (wallet_service->getCurrentWalletName() != wallet_name) {
            result["error"] = "Wallet selection changed during export";
            result["error_code"] = "wallet_selection_changed";
            return result;
        }
        if (RefuseAfterLegacyTransparentRead(ctx, wallet_service, result)) return result;
        std::filesystem::rename(temporary.path, target.path);
        temporary.path.clear();

        result["filename"] = filename;
        result["transactions_exported"] = exported;
        result["success"] = true;

        if (ctx.logger) {
            ctx.logger->info("[wallet.exportcsv] Exported " + std::to_string(exported) +
                " transactions to " + filename);
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to export CSV: ") + e.what();
    }

    return result;
}

// ═══════════════════════════════════════════════════════════════
// Wallet Recovery & Rescan Methods (Phase 33.5)
// ═══════════════════════════════════════════════════════════════

/**
 * wallet.rescanblockchain - Rescan blockchain for wallet transactions
 *
 * This uses Utreexo proofs for fast verification when available.
 *
 * Params:
 *   [0] start_height: int - Starting block height (default: 0)
 *   [1] stop_height: int - Ending block height (default: current tip)
 *
 * Returns: {start_height, stop_height, progress}
 */
// Lasting restore status (wallet/restore_recovery.h). Restores whose own
// rescan is running, by wallet name: a record left "in_progress" with no
// running restore was interrupted (the node stopped during it).
static std::mutex g_running_restores_mutex;
static std::set<std::string> g_running_restores;

struct RunningRestore {
    std::string name;
    explicit RunningRestore(std::string wallet) : name(std::move(wallet)) {
        std::lock_guard<std::mutex> lock(g_running_restores_mutex);
        g_running_restores.insert(name);
    }
    ~RunningRestore() {
        std::lock_guard<std::mutex> lock(g_running_restores_mutex);
        g_running_restores.erase(name);
    }
    RunningRestore(const RunningRestore&) = delete;
    RunningRestore& operator=(const RunningRestore&) = delete;
};

static bool RestoreRunning(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_running_restores_mutex);
    return g_running_restores.count(name) != 0;
}

// Writes the record into `name` only, under a database lease: the open wallet
// cannot change while a lease is held, so it never lands in another wallet.
static bool RecordRestoreRecovery(dinero::WalletManager& wallet, const std::string& name,
                                  const dinero::wallet::RestoreRecoveryRecord& record) {
    try {
        auto lease = wallet.AcquireDatabaseLease();
        if (!lease->Database() || lease->WalletName() != name) {
            dinero::g_logger.warning("Restore status of wallet " + name + " not recorded: another wallet is open");
            return false;
        }
        wallet.setSetting(dinero::wallet::kRestoreRecoverySetting, dinero::wallet::EncodeRestoreRecovery(record));
        return true;
    } catch (const std::exception& e) {
        dinero::g_logger.error("Restore status of wallet " + name + " not recorded: " + e.what());
        return false;
    }
}

// The restore's P2MR addresses (wallet/restore_recovery.h) that wallet `name`
// holds: the run registered from index 0, and the highest of them with chain
// history. History is any coin the wallet recorded at one, spent or not (the
// rescan keeps spent coins, marked spent). nullopt: `name` is not open.
struct RestoreP2MRState {
    size_t window = 0;
    std::optional<uint32_t> highest_used;
};

static std::optional<RestoreP2MRState> ReadRestoreP2MRState(dinero::WalletManager& wallet,
                                                            const std::string& name) {
    auto lease = wallet.AcquireDatabaseLease();
    if (!lease->Database() || lease->WalletName() != name) return std::nullopt;
    RestoreP2MRState state;
    const auto path = wallet.GetV7P2MRStorePath();
    if (path.empty() || !std::filesystem::exists(dinero::wallet::Utf8Path(path))) return state;
    dinero::wallet::V7P2MRStore store;
    if (store.OpenExistingReadOnly(path) != dinero::wallet::V7P2MRStore::OpenResult::Ok) return state;
    std::set<uint32_t> registered;
    std::map<std::string, uint32_t> index_of_script;  // lowercase hex scriptPubKey, as the rescan stores it
    static constexpr char kHex[] = "0123456789abcdef";
    for (const auto& row : store.ListByWallet(dinero::WalletManager::kOpenWalletId)) {
        const auto index = dinero::wallet::RestoreP2mrIndex(row.derivation_path, row.leaf_index);
        if (!index) continue;
        registered.insert(*index);
        std::string script;
        for (const auto byte : dinero::wallet::BuildP2MRScriptPubKey(row.merkle_root)) {
            script.push_back(kHex[byte >> 4]);
            script.push_back(kHex[byte & 15]);
        }
        index_of_script.emplace(std::move(script), *index);
    }
    state.window = dinero::wallet::RestoreP2mrWindow(registered);
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(lease->Database(), "SELECT DISTINCT script_pubkey FROM utxos WHERE script_pubkey LIKE '5320%'",
                           -1, &raw, nullptr) != SQLITE_OK)
        throw std::runtime_error(std::string("P2MR history unavailable: ") + sqlite3_errmsg(lease->Database()));
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> used(raw, sqlite3_finalize);
    int rc;
    while ((rc = sqlite3_step(used.get())) == SQLITE_ROW) {
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(used.get(), 0));
        if (!text) continue;
        const auto found = index_of_script.find(text);
        if (found != index_of_script.end() && (!state.highest_used || found->second > *state.highest_used))
            state.highest_used = found->second;
    }
    if (rc != SQLITE_DONE)
        throw std::runtime_error(std::string("P2MR history unavailable: ") + sqlite3_errmsg(lease->Database()));
    return state;
}

static bool P2MRMasterMissing(dinero::WalletManager& wallet) {
    return wallet.getSetting(dinero::WalletManager::kRecoveredPqMasterSetting).empty();
}

/**
 * wallet.getrestorestatus - the open wallet's lasting restore status only
 * ({walletname, restore_recovery?}). Unlike wallet.getwalletinfo it reads
 * no balance, so it answers while a wallet's history is still being
 * recovered (when wallet.getwalletinfo refuses).
 */
din::Json rpc_context_wallet_getrestorestatus(const ExecutionContext& ctx, const din::Json& params) {
    (void)params;
    din::Json result;
    auto wallet_service = ctx.daemon && ctx.daemon->wallet
        ? std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet) : nullptr;
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }
    try {
        auto& mgr = wallet_service->get();
        result["walletname"] = mgr.current();
        if (auto recovery = RestoreRecoveryJson(mgr); !recovery.isNull())
            result["restore_recovery"] = recovery;
    } catch (const std::exception& e) {
        result["error"] = std::string("Restore status unavailable: ") + e.what();
    }
    return result;
}

din::Json rpc_context_wallet_rescanblockchain(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }
    auto chainstate_service = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
    if (!chainstate_service) {
        result["error"] = "Chainstate service not available";
        return result;
    }

    const auto readiness = CheckRescanReadiness(chainstate_service);
    if (!readiness.ok) {
        result["error"] = readiness.reason;
        if (!readiness.error_code.empty()) result["error_code"] = readiness.error_code;
        result["rescan_blocked"] = true;
        return result;
    }
    if (RefuseIfLegacyTransparentAddressMutation(ctx, wallet_service, result)) return result;

    try {
        uint32_t current_height = chainstate_service->getBlockHeight();
        int start_height = 0;
        int stop_height = static_cast<int>(current_height);

        // Phase 35.1: UX improvement - support start_height parameter
        if (params.size() >= 1 && params[0].isInt()) {
            start_height = params[0].asInt();
        }

        // Phase 35.1: UX improvement - support stop_height parameter
        if (params.size() >= 2 && params[1].isInt()) {
            stop_height = params[1].asInt();
            // Clamp to current chain height
            if (stop_height > static_cast<int>(current_height)) {
                stop_height = static_cast<int>(current_height);
            }
        }

        // Validate range
        if (start_height < 0) start_height = 0;
        if (stop_height < start_height) {
            result["error"] = "stop_height cannot be less than start_height";
            return result;
        }

        if (ctx.logger) {
            ctx.logger->info("[wallet.rescanblockchain] Starting block-scanning rescan from height " +
                std::to_string(start_height) + " to " + std::to_string(stop_height));
        }

        auto& wallet = wallet_service->get();
        const std::string rescanned_wallet = wallet.current();

        // A full rescan that may finish an unfinished restore first issues
        // the P2MR look-ahead the restore did not (it may have failed, or
        // the node stopped before it): without it the rescan cannot find
        // P2MR coins, nor finish the restore. Needs the wallet unlocked.
        const bool full_rescan = start_height == 0 && stop_height == static_cast<int>(current_height);
        bool finishes_restore = false;
        {
            const auto restored = dinero::wallet::DecodeRestoreRecovery(
                wallet.getSetting(dinero::wallet::kRestoreRecoverySetting));
            finishes_restore = restored && restored->route == "rescan" && restored->state != "complete" &&
                               full_rescan && !RestoreRunning(rescanned_wallet);
            if (finishes_restore) RecoverRestoreP2MR(ctx, result, din::obj(), rescanned_wallet, nullptr);
        }

        // Phase 39: Access ChainDB via ChainstateService
        auto chainstate = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (!chainstate) {
            result["error"] = "Chainstate service not available";
            return result;
        }
        auto* chain_db = chainstate->GetChainDB();
        if (!chain_db) {
            result["error"] = "Chain database not available";
            return result;
        }

        // A loaded snapshot may select a base far above the durable replay
        // tip. The legacy scanner reads through ChainDB::getTip(), not the
        // selected height used by this RPC's progress/result below. Refuse
        // before cleanup or wallet progress writes instead of scanning only
        // genesis and claiming that all pre-base bodies were visited. This
        // grants no snapshot, transparent-index or Orchard recovery receipt.
        const auto selected_source = chainstate->GetSyncSnapshot();
        const auto durable_source = chain_db->getTip();
        if (!durable_source.ok() || durable_source->height < 0 ||
            selected_source.active_tip_height != current_height ||
            uint32_t(durable_source->height) != current_height ||
            durable_source->hash != selected_source.active_tip_hash) {
            result["error"] = "Historical rescan source is not the selected active tip; snapshot recovery is required";
            result["rescan_blocked"] = true;
            return result;
        }

        // ═══════════════════════════════════════════════════════════════
        // USE BLOCK-SCANNING RESCAN (not forEachUTXO).
        // Dinero is a Utreexo node — the full UTXO set is NOT stored in
        // RocksDB. forEachUTXO only returns a tiny subset. The correct
        // approach scans each block's transactions for wallet outputs.
        // WalletManager::rescanBlockchain() handles:
        //   - Gap-limit address derivation (20 external + 20 change)
        //   - watch_scripts matching against block outputs
        //   - Spend tracking (inputs consuming wallet UTXOs)
        //   - Reorg safety (clears UTXOs >= start_height)
        // ═══════════════════════════════════════════════════════════════
        constexpr int kRescanGapLimit = 20;
        std::optional<dinero::storage::ChainDbWalletView> chain_view;
        if (chain_db)
            chain_view.emplace(*chain_db,
                               ctx.daemon ? ctx.daemon->block_storage.get() : nullptr,
                               chainstate->typedWalletBlockReader());
        bool rescan_ok = wallet.rescanBlockchain(
            start_height,
            kRescanGapLimit,
            chain_view ? &*chain_view : nullptr);

        if (!rescan_ok) {
            // The scan is one database transaction: a failed one changed no coin.
            std::string failure = "Block-scanning rescan failed";
            if (chainstate->FullNodeStartedFromOrchardSnapshot())
                failure += ". This node was started from a snapshot and does not have the older blocks a full rescan "
                           "reads. The wallet's coins and balance were not changed.";
            result["error"] = failure;
            return result;
        }

        // Phase 35.1: Enhanced UX response format
        result["start_height"] = static_cast<Json::Int>(start_height);
        result["stop_height"] = static_cast<Json::Int>(stop_height);
        result["scanned_blocks"] = static_cast<Json::Int>(stop_height - start_height + 1);

        // Phase 35.1: UX improvements - progress and completion status
        result["complete"] = true;
        result["progress"] = 1.0;
        result["success"] = true;

        // A full rescan finishes a restore whose own rescan did not (see
        // RescanCompletesRestore), once its P2MR window covers the gap past
        // every P2MR address with history: each widening is rescanned.
        const auto restored = dinero::wallet::DecodeRestoreRecovery(
            wallet.getSetting(dinero::wallet::kRestoreRecoverySetting));
        if (restored && finishes_restore && !result.isMember("p2mr_error")) {
            const bool covered = RecoverRestoreP2MR(ctx, result, din::obj(), rescanned_wallet, [&] {
                return wallet.current() == rescanned_wallet &&
                       wallet.rescanBlockchain(0, kRescanGapLimit, chain_view ? &*chain_view : nullptr);
            });
            if (dinero::wallet::RescanCompletesRestore(*restored, RestoreRunning(rescanned_wallet), full_rescan,
                                                       !P2MRMasterMissing(wallet), covered) &&
                RecordRestoreRecovery(wallet, rescanned_wallet, {"rescan", "complete", "", false}))
                result["restore_recovery"] = "complete";
        }

    } catch (const std::exception& e) {
        result["error"] = std::string("Rescan failed: ") + e.what();
    }

    return result;
}

/**
 * wallet.signpsbt - Alias for wallet.processpsbt (sign a PSBT)
 *
 * Bitcoin Core compatible alias.
 */
din::Json rpc_context_wallet_signpsbt(const ExecutionContext& ctx, const din::Json& params) {
    return rpc_context_wallet_processpsbt(ctx, params);
}

/**
 * wallet.abortrescan - Abort an ongoing blockchain rescan
 */
din::Json rpc_context_wallet_abortrescan(const ExecutionContext& ctx, const din::Json& params) {
    (void)params;
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    uint32_t chain_height = 0;
    if (ctx.daemon->chainstate) {
        auto chainstate = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (chainstate) {
            chain_height = chainstate->getBlockHeight();
        }
    }

    const auto scan_status = wallet_service->get().GetScanStatus(chain_height);
    result["abort_supported"] = false;
    result["is_scanning"] = scan_status.is_scanning;
    result["scan_height"] = static_cast<Json::UInt>(scan_status.scan_height);
    result["chain_height"] = static_cast<Json::UInt>(scan_status.chain_height);
    result["success"] = false;

    if (scan_status.is_scanning) {
        result["error"] = "Active scan detected but abort is not supported by current WalletManager API";
    } else {
        result["error"] = "No active wallet rescan to abort";
    }

    return result;
}

// ═══════════════════════════════════════════════════════════════
// Label and Address Book Methods
// ═══════════════════════════════════════════════════════════════

din::Json rpc_context_wallet_setlabel(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.size() < 2 || !params[0].is<std::string>() || !params[1].is<std::string>()) {
        result["error"] = "Usage: wallet.setlabel <address> <label>";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        std::string address = params[0].as<std::string>();
        std::string label = params[1].as<std::string>();
        wallet_service->get().setAddressLabel(address, label);
        result["success"] = true;
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to set label: ") + e.what();
    }

    return result;
}

din::Json rpc_context_wallet_getlabel(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.getlabel <address>";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        std::string address = params[0].as<std::string>();
        auto label = wallet_service->get().getAddressLabel(address);
        if (label) {
            result["label"] = *label;
        } else {
            result["label"] = din::Json();  // null
        }
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to get label: ") + e.what();
    }

    return result;
}

// ═══════════════════════════════════════════════════════════════
// Wallet Management Methods
// ═══════════════════════════════════════════════════════════════

/**
 * wallet.listwallets - List all available wallets
 *
 * Returns array of wallet objects with metadata:
 * - name: Wallet name (user-defined label)
 * - encrypted: Whether wallet is encrypted
 * - network: Network (mainnet/testnet/regtest)
 *
 * Example:
 * > wallet.listwallets
 * [
 *   {"name": "Mining", "encrypted": true, "network": "mainnet"},
 *   {"name": "Daily Spend", "encrypted": false, "network": "mainnet"}
 * ]
 */
din::Json rpc_context_wallet_listwallets(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result = din::arr();

    if (!ctx.daemon || !ctx.daemon->wallet) {
        return result;  // Empty array if no wallet service
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        return result;
    }

    try {
        auto wallets = wallet_service->listWallets();
        // Each wallet's BIP32 master fingerprint, from the registry: the
        // identity that is the same on every device for one recovery phrase.
        const auto fingerprints = wallet_service->get().listWalletFingerprints();
        for (const auto& name : wallets) {
            din::Json wallet_obj;
            wallet_obj["name"] = name;
            if (const auto it = fingerprints.find(name); it != fingerprints.end())
                wallet_obj["fingerprint"] = it->second;
            result.append(wallet_obj);
        }
    } catch (const std::exception& e) {
        // Return empty array on error
        dinero::g_logger.error("[RPC] wallet.listwallets error: " + std::string(e.what()));
    }

    return result;
}

/**
 * wallet.open - Open/switch active wallet
 *
 * Parameters:
 * - wallet_name (required): Wallet name to open
 *
 * Accepted parameter formats:
 * - Array: ["wallet_name"]
 * - Object: {"name":"wallet_name"}
 */
din::Json rpc_context_wallet_open(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    std::string wallet_name;
    if (params.isArray()) {
        if (!params.empty() && params[0].isString()) {
            wallet_name = params[0].asString();
        }
    } else if (params.isObject()) {
        if (params.isMember("name") && params["name"].isString()) {
            wallet_name = params["name"].asString();
        } else if (params.isMember("wallet_name") && params["wallet_name"].isString()) {
            wallet_name = params["wallet_name"].asString();
        }
    }

    if (wallet_name.empty()) {
        result["error"] = "Usage: wallet.open <wallet_name>";
        return result;
    }

    try {
        auto& mgr = wallet_service->get();

        if (!mgr.exists(wallet_name)) {
            result["error"] = "Wallet '" + wallet_name + "' not found";
            return result;
        }

        mgr.open(wallet_name);
        wallet_service->EnsureRuntimeWalletBindings();

        result["success"] = true;
        result["wallet_name"] = mgr.getCurrentWalletName();
        result["encrypted"] = mgr.isWalletEncrypted();
        result["locked"] = mgr.isWalletLocked();
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to open wallet: ") + e.what();
    }

    return result;
}

/**
 * wallet.unload - Unload the active wallet
 *
 * Parameters:
 * - wallet_name (optional): If provided, must match the currently active wallet
 *
 * Accepted parameter formats:
 * - Array: ["wallet_name"]
 * - Object: {"name":"wallet_name"}
 */
din::Json rpc_context_wallet_unload(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    std::string requested_wallet_name;
    if (params.isArray()) {
        if (!params.empty() && params[0].isString()) {
            requested_wallet_name = params[0].asString();
        }
    } else if (params.isObject()) {
        if (params.isMember("name") && params["name"].isString()) {
            requested_wallet_name = params["name"].asString();
        } else if (params.isMember("wallet_name") && params["wallet_name"].isString()) {
            requested_wallet_name = params["wallet_name"].asString();
        }
    }

    try {
        auto& mgr = wallet_service->get();
        if (!mgr.hasActiveWallet()) {
            result["success"] = true;
            result["unloaded"] = false;
            result["message"] = "No active wallet loaded";
            return result;
        }

        const std::string active_wallet_name = mgr.getCurrentWalletName();
        if (!requested_wallet_name.empty() && requested_wallet_name != active_wallet_name) {
            result["error"] = "Active wallet is '" + active_wallet_name + "', not '" + requested_wallet_name + "'";
            return result;
        }

        mgr.unload();
        result["success"] = true;
        result["unloaded"] = true;
        result["wallet_name"] = active_wallet_name;
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to unload wallet: ") + e.what();
    }

    return result;
}

/**
 * wallet.rename - Rename an existing wallet
 *
 * Renames a wallet that is not open: its registry row (same id, so the
 * wallet selection is kept) and its files under wallets/. The new name is
 * stored in clean form (see WalletManager::canonicalWalletName) and returned.
 *
 * Parameters:
 * - old_name (required): Current wallet name
 * - new_name (required): New wallet name
 *
 * Example:
 * > wallet.rename "default" "Mining Wallet"
 * {"success": true, "name": "Mining Wallet"}
 */
din::Json rpc_context_wallet_rename(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!params.isArray() || params.size() < 2) {
        result["error"] = "Usage: wallet.rename <old_name> <new_name>";
        return result;
    }

    std::string old_name = params[0].asString();
    std::string new_name = params[1].asString();

    if (old_name.empty() || new_name.empty()) {
        result["error"] = "Wallet names cannot be empty";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Wallet service not initialized";
        return result;
    }

    try {
        auto& mgr = wallet_service->get();

        if (!mgr.exists(old_name)) {
            result["error"] = "Wallet '" + old_name + "' not found";
            return result;
        }

        // The name the wallet will be stored under, checked and returned.
        const std::string stored_name = dinero::WalletManager::canonicalWalletName(new_name);
        if (stored_name.empty()) {
            result["error"] = "Invalid new wallet name";
            return result;
        }
        if (mgr.exists(stored_name)) {
            result["error"] = "Wallet '" + stored_name + "' already exists";
            return result;
        }

        // The process keeps the last used wallet's shielded note store open;
        // close it if it is this wallet's, so a later wallet under the old
        // name can never be handed the renamed wallet's store.
        if (!(mgr.hasActiveWallet() && mgr.getCurrentWalletName() == old_name)) {
            dinero::wallet::shielded_ops::ReleaseRuntimeStoreOfWallet(old_name);
        }

        // Renames the registry row and the wallet's files.
        mgr.rename(old_name, stored_name);

        result["success"] = true;
        result["name"] = stored_name;
        result["old_name"] = old_name;

    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to rename wallet: ") + e.what();
    }

    return result;
}

// ═══════════════════════════════════════════════════════════════
// Utility Methods
// ═══════════════════════════════════════════════════════════════

din::Json rpc_context_wallet_rescan(const ExecutionContext& ctx, const din::Json& params) {
    return rpc_context_wallet_rescanblockchain(ctx, params);
}

din::Json rpc_context_wallet_settxfee(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (params.empty() || !params[0].is<double>()) {
        result["error"] = "Usage: wallet.settxfee <fee_rate>";
        return result;
    }

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    const double fee_rate = params[0].as<double>();
    if (fee_rate <= 0.0 || !std::isfinite(fee_rate)) {
        result["error"] = "Fee rate must be a positive finite number";
        return result;
    }

    std::ostringstream fee_rate_stream;
    fee_rate_stream << std::fixed << std::setprecision(8) << fee_rate;
    wallet_service->get().setSetting("wallet.txfee_din_kb", fee_rate_stream.str());

    result["success"] = true;
    result["fee_rate_din_kb"] = fee_rate;
    result["setting_key"] = "wallet.txfee_din_kb";
    return result;
}

din::Json rpc_context_wallet_listaddresseswithbalances(const ExecutionContext& ctx, const din::Json& params) {
    (void)params;
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) {
        result["error"] = "No active wallet";
        return result;
    }

    try {
        if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) return result;
        auto addresses = wallet_service->get().listAddresses(true);
        din::Json addr_array = din::arr();
        const bool transparent_only = ReadLegacyTransparentScope(wallet_service,
            wallet_service->getCurrentWalletName()) ==
            dinero::WalletManager::LegacyTransparentState::Complete;

        auto build_path = [](const dinero::AddressRow& addr_row) -> std::string {
            if (addr_row.account < 0) {
                return "imported";
            }
            const bool is_taproot = AddressRowIsTaproot(addr_row);
            const int purpose = is_taproot ? 86 : 84;
            return BuildStandardDerivationPath(
                static_cast<uint32_t>(purpose),
                addr_row.account,
                addr_row.change,
                addr_row.index);
        };

        for (const auto& addr_row : addresses) {
            auto balance = addr_row.script_pubkey.empty()
                               ? wallet_service->get().getAddressBalance(addr_row.address)
                               : wallet_service->get().getScriptPubKeyBalance(addr_row.script_pubkey);
            if (balance.total > 0.0) {
                din::Json addr_obj;
                addr_obj["address"] = addr_row.address;
                if (addr_row.label) {
                    addr_obj["label"] = *addr_row.label;
                }
                addr_obj["account"] = addr_row.account;
                addr_obj["change"] = addr_row.change;
                addr_obj["index"] = addr_row.index;
                addr_obj["external"] = addr_row.external;
                addr_obj["type"] = addr_row.type;
                if (!addr_row.script_pubkey.empty()) {
                    addr_obj["scriptPubKey"] = addr_row.script_pubkey;
                }
                addr_obj["path"] = build_path(addr_row);
                addr_obj["balance"] = balance.total;
                addr_obj["confirmed"] = balance.confirmed;
                addr_obj["unconfirmed"] = balance.unconfirmed;
                addr_obj["immature"] = balance.immature;
                addr_obj["spendable"] = transparent_only
                    ? din::Json(Json::nullValue) : din::Json(balance.spendable);
                addr_obj["utxo_count"] = balance.utxo_count;
                addr_array.append(addr_obj);
            }
        }

        if (RefuseIfLegacyTransparentTipNotCurrent(ctx, wallet_service, result)) return result;
        result = addr_array;
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to list addresses with balances: ") + e.what();
    }

    return result;
}

din::Json rpc_context_wallet_generateqrcode(const ExecutionContext& ctx, const din::Json& params) {
    (void)ctx;
    din::Json result;

    if (params.empty() || !params[0].is<std::string>()) {
        result["error"] = "Usage: wallet.generateqrcode <address> [amount] [label] [message]";
        return result;
    }

    const std::string address = params[0].as<std::string>();
    if (address.empty()) {
        result["error"] = "Address cannot be empty";
        return result;
    }

    auto url_encode = [](const std::string& value) -> std::string {
        std::ostringstream encoded;
        encoded << std::hex << std::uppercase;
        for (unsigned char c : value) {
            if ((c >= 'a' && c <= 'z') ||
                (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') ||
                c == '-' || c == '_' || c == '.' || c == '~') {
                encoded << static_cast<char>(c);
            } else {
                encoded << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(c);
            }
        }
        return encoded.str();
    };

    std::vector<std::string> query_parts;
    if (params.size() >= 2 && params[1].isNumeric()) {
        std::ostringstream amount_stream;
        amount_stream << std::fixed << std::setprecision(8) << params[1].asDouble();
        query_parts.push_back("amount=" + amount_stream.str());
    }
    if (params.size() >= 3 && params[2].is<std::string>()) {
        const std::string label = params[2].as<std::string>();
        if (!label.empty()) {
            query_parts.push_back("label=" + url_encode(label));
        }
    }
    if (params.size() >= 4 && params[3].is<std::string>()) {
        const std::string message = params[3].as<std::string>();
        if (!message.empty()) {
            query_parts.push_back("message=" + url_encode(message));
        }
    }

    std::string uri = "dinero:" + address;
    if (!query_parts.empty()) {
        uri += "?";
        for (size_t i = 0; i < query_parts.size(); ++i) {
            if (i != 0) {
                uri += "&";
            }
            uri += query_parts[i];
        }
    }

    result["success"] = true;
    result["address"] = address;
    result["uri"] = uri;
    result["format"] = "bip21";
    result["qr_content"] = uri;
    return result;
}

// Taproot index 0 is derived by RpcCreateHDWallet. This adds P2MR index 0 and,
// when history is ready, Orchard account 0. A snapshot-backed first run may
// explicitly defer Orchard, with no private receiver issued until authenticated
// history is available. Address failures never undo wallet creation; callers
// must check the returned per-receiver state.
static void AddCreationReceiveAddresses(const ExecutionContext& ctx, din::Json& result,
                                        bool defer_orchard) {
    try {
        if (auto* p2mr = g_rpcRegistry.lookup("wallet.getnewp2mraddress")) {
            din::Json p2mr_params;
            p2mr_params["account"] = 0;
            p2mr_params["change"] = 0;
            p2mr_params["address_index"] = 0;
            p2mr_params["leaf_index"] = 0;
            p2mr_params["label"] = "";
            const auto issued = (*p2mr)(ctx, p2mr_params);
            if (issued.isMember("address") && issued["address"].isString())
                result["first_p2mr_address"] = issued["address"];
            else
                result["p2mr_error"] = issued.isMember("error") ? issued["error"] : din::Json("unavailable");
        } else {
            result["p2mr_error"] = "wallet.getnewp2mraddress handler not registered";
        }
    } catch (const std::exception& e) {
        result["p2mr_error"] = e.what();
    }
#if DINERO_WALLET_RAW_ORCHARD
    if (defer_orchard) {
        // The newly generated wallet has no Orchard account or disclosed
        // Orchard receiver. Its authenticated history can finish in the
        // background while Taproot/P2MR are already usable.
        result["orchard_deferred"] = true;
    } else {
        try {
            din::Json orchard_params;
            orchard_params["account"] = 0;
            const auto orchard = rpc_context_wallet_orchard_createaccount(ctx, orchard_params);
            if (orchard.isMember("address") && orchard["address"].isString())
                result["first_orchard_address"] = orchard["address"];
            else
                result["orchard_error"] = orchard.isMember("error") ? orchard["error"] : din::Json("unavailable");
        } catch (const std::exception& e) {
            result["orchard_error"] = e.what();
        }
    }
#else
    (void)defer_orchard;
    result["orchard_error"] = "Orchard wallet backend unavailable";
#endif
    // Bitcoin, from the same recovery words (the built-in Bitcoin wallet's
    // account), when this node runs its Bitcoin client: the new wallet can
    // be paid bitcoin, and sell DIN for it, without a further step. Absent
    // on a node that does not run it; never an error of wallet creation.
    try {
        if (auto* btc = g_rpcRegistry.lookup("btc.enable")) {
            const auto enabled = (*btc)(ctx, din::Json(Json::objectValue));
            if (enabled.isObject() && enabled.isMember("address") && enabled["address"].isString())
                result["first_btc_address"] = enabled["address"];
        }
    } catch (const std::exception&) {
    }
}

din::Json rpc_context_wallet_createhd(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    // Opt-in for the desktop first-run wizard. Older callers keep the
    // all-receivers-ready contract. A deferred Orchard receiver is never
    // advertised as an address and must be set up after history is ready.
    if (params.isObject() && params.isMember("allow_deferred_orchard") &&
        !params["allow_deferred_orchard"].isBool()) {
        result["error"] = "allow_deferred_orchard must be a boolean";
        return result;
    }
    if (params.isObject() && params.isMember("name_from_first_address") &&
        !params["name_from_first_address"].isBool()) {
        result["error"] = "name_from_first_address must be a boolean";
        return result;
    }
    const bool allow_deferred_orchard = params.isObject() &&
        params.get("allow_deferred_orchard", false).asBool();

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    uint32_t birth_height = ctx.daemon->chainstate ? ctx.daemon->chainstate->getBlockHeight() : 0;
    // A first run bootstrapping from a snapshot must not seal a placeholder
    // birth (0 before the load, or a height not yet advanced to the base).
    // Refuse before creating anything; the caller retries once the node is at
    // its snapshot base.
    if (const auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        source && source->WalletBirthPrecedesSnapshot(birth_height)) {
        result["error"] = "The node is still loading its starting snapshot; wallet was not created. Retry in a few minutes.";
        result["error_code"] = "snapshot_bootstrap_pending";
        result["retryable"] = true;
        return result;
    }
    // Refuse before creating anything on a node that could never credit the
    // wallet (see ChainstateService::NativeWalletServable).
    if (const auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate)) {
        std::string unservable;
        if (!source->NativeWalletServable(&unservable)) {
            result["error"] = unservable;
            result["error_code"] = "native_wallet_unservable";
            result["retryable"] = false;
            return result;
        }
    }
#if DINERO_WALLET_RAW_ORCHARD
    bool defer_orchard = false;
    // The default post-activation contract promises an Orchard receiver and
    // refuses before wallet creation until its history is authenticated.
    // The explicit desktop fast path returns a typed, visible deferred state
    // with no Orchard receiver; it never advertises a partial receiver.
    if (birth_height >= dinero::Params().orchard_activation_height) {
        const auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        // Only a new, sealed-birth wallet on an authenticated full-v6
        // snapshot may take the opt-in fast path. No Orchard key/account or
        // address is issued before the full history source becomes usable.
        defer_orchard = allow_deferred_orchard && source &&
            source->IsAssumeUTXOActive() && source->HasOrchardSnapshotHistorySource();
        if (!defer_orchard) {
            // The read refuses when a block is delivered while it runs, which
            // during a first run's catch-up is nearly every time. It is asked
            // again for a few seconds before the user is told to come back.
            const auto replay = source ? dinero::ReadRuntimeReplayWithRetry(
                    [&] { return source->getRuntimeAccountReplay(); },
                    [&] { return source->PhoneReplayCaptureCounts().first > 0; }) :
                dinero::StatusOr<std::shared_ptr<const dinero::RuntimeAccountReplay>>(dinero::Status::Invalid);
            if (!replay.ok()) {
                result["error"] = "Orchard history is not ready; wallet was not created. Retry after history sync.";
                result["error_code"] = "orchard_history_pending";
                result["retryable"] = replay.status()==dinero::Status::NotFound ||
                    replay.status()==dinero::Status::Invalid;
                result["source_status"] = dinero::StatusToString(replay.status());
                return result;
            }
        }
    }
#else
    (void)allow_deferred_orchard;
    const bool defer_orchard = false;
#endif
    // The history read above takes from a moment to a minute or more (its
    // first build, then the bounded retry), and blocks keep arriving: the
    // birth is the chain height when the wallet is created, not when the
    // request came in. Nothing is held across that wait (no selected lock, no
    // wallet lease, no creation owner). A height that moved is put through
    // the snapshot guard again before anything is created.
    if (ctx.daemon->chainstate) {
        const uint32_t now_height = ctx.daemon->chainstate->getBlockHeight();
        if (now_height != birth_height) {
            birth_height = now_height;
            if (const auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
                source && source->WalletBirthPrecedesSnapshot(birth_height)) {
                result["error"] = "The node is still loading its starting snapshot; wallet was not created. Retry in a few minutes.";
                result["error_code"] = "snapshot_bootstrap_pending";
                result["retryable"] = true;
                return result;
            }
        }
    }
    auto creation_owner = wallet_service->AcquireCreationOwner();
    result = dinero::rpc::RpcCreateHDWallet(params, &wallet_service->get(), birth_height);
    if (!result.isMember("error")) {
        wallet_service->EnsureRuntimeWalletBindings();
        const bool encrypted = result.isMember("encrypted") && result["encrypted"].asBool();
        if (encrypted) {
            std::string password = params.isArray()&&params.size()>3&&params[3].isString()
                ? params[3].asString()
                : params.isObject()&&params.isMember("password")&&params["password"].isString()
                    ? params["password"].asString() : std::string();
            struct ClearPassword {
                std::string& value;
                ~ClearPassword() { if (!value.empty()) OPENSSL_cleanse(value.data(), value.size()); }
            } clear_password{password};
            try {
                if (password.empty()) throw std::runtime_error("Creation password unavailable");
                wallet_service->get().unlockWallet(password, 0);
                AddCreationReceiveAddresses(ctx, result, defer_orchard);
                wallet_service->get().lockWallet();
            } catch (const std::exception& e) {
                if (!wallet_service->get().isWalletLocked()) {
                    try { wallet_service->get().lockWallet(); } catch(...) {}
                }
                if (!result.isMember("first_p2mr_address")) result["p2mr_error"] = e.what();
                if (!result.isMember("first_orchard_address")) result["orchard_error"] = e.what();
            }
        } else {
            AddCreationReceiveAddresses(ctx, result, defer_orchard);
        }
        result["addresses_ready"] = result.isMember("first_address") &&
            result.isMember("first_p2mr_address") && result.isMember("first_orchard_address");
    }
    return result;
}

din::Json rpc_context_wallet_recoversnapshot(const ExecutionContext& ctx,const din::Json& params){
    din::Json result;
    if(!ctx.daemon){result["error"]="Wallet recovery context unavailable";return result;}
    const auto service=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    const auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
    if(!service||!source||!params.isObject()||!params["walletname"].isString()||!params["expected_first_address"].isString()){
        result["error"]="Expected wallet identity and first address are required";return result;
    }
    try{
        auto use=dinero::WalletService::AcquireWalletUse(service);auto& wallet=use->Wallet();uint64_t session;
        {auto lease=wallet.AcquireDatabaseLease();const auto addresses=wallet.listAddresses(false);
         if(lease->WalletName()!=params["walletname"].asString()||addresses.empty()||
            addresses.front().address!=params["expected_first_address"].asString()){
            result["error"]="Active wallet differs from requested recovery wallet";return result;
         }session=lease->Session();}
        std::string error;dinero::ChainstateService::SnapshotRecoveryOutcome outcome;
        const auto recovered=source->RecoverTransparentSnapshotWallet(wallet,&error,session,false,&outcome);
        if(!recovered){
            result["error"]=error;
            // Permanent capability refusals must not be hot-retried: both
            // phone apps retry any retryable error every 15 seconds, and an
            // Orchard-active node with NO configured V5 source cannot clear
            // without provisioning (2026-11-11-native-v6-wallet-recovery-
            // design.md). Everything else (locks, sessions, safe mode, typed
            // history still downloading) stays retryable. The classification
            // is the recovery function's typed outcome, not a string match.
            result["retryable"]=outcome.refusal!=
                dinero::ChainstateService::SnapshotRecoveryOutcome::Refusal::PermanentCapability;
            return result;
        }
        result["success"]=true;result["recovered_height"]=Json::UInt64(*recovered);
        // The apps accept exactly this scope for a compact-v6 receipt; the
        // legacy scope only qualifies a pre-Orchard base.
        result["scope"]=outcome.composed_v6
            ?"transparent-current-coins-and-post-snapshot-history-v6"
            :"transparent-current-coins-and-post-snapshot-history";
        result["whole_wallet_certified"]=false;
        return result;
    }catch(const std::exception& e){result["error"]=e.what();return result;}
}

// Regtest-only test settings of a restore's P2MR recovery, never read on
// another network. DINERO_TEST_RESTORE_P2MR_MAX_WIDENINGS lowers the limit on
// widenings (it cannot raise it). DINERO_TEST_RESTORE_LOCK_FAILURES lists
// which of this node process's restore lock attempts (1, 2, ...) fail.
static int RestoreP2MRMaxWidenings() {
    constexpr int limit = dinero::wallet::kRestoreP2mrMaxWidenings;
    if (dinero::GetActiveChain() != dinero::Chain::REGTEST) return limit;
    const char* value = std::getenv("DINERO_TEST_RESTORE_P2MR_MAX_WIDENINGS");
    if (!value) return limit;
    try {
        size_t used = 0;
        const int lowered = std::stoi(value, &used);
        if (value[used] == '\0' && lowered >= 0 && lowered < limit) return lowered;
    } catch (const std::exception&) {
    }
    return limit;
}

static void LockRestoredWallet(dinero::WalletManager& mgr) {
    if (dinero::GetActiveChain() == dinero::Chain::REGTEST) {
        if (const char* failures = std::getenv("DINERO_TEST_RESTORE_LOCK_FAILURES")) {
            static std::atomic<int> attempts{0};
            const std::string attempt = std::to_string(++attempts);
            std::stringstream list(failures);
            for (std::string item; std::getline(list, item, ',');)
                if (item == attempt) throw std::runtime_error("regtest-only forced lock failure");
        }
    }
    mgr.lockWallet();
}

// Recovers the P2MR addresses of restored wallet `name` (wallet/
// restore_recovery.h): registers its window from index 0 up to the gap past
// the highest one with history. With `rescan`, rescans after each widening
// until the window covers that gap, and returns whether it does; without,
// registers once (before the first rescan) and returns false. Any failure is
// reported in result["p2mr_error"], never fatal; result
// ["p2mr_addresses_recovered"] is the window. An encrypted wallet is unlocked
// with the password in `params` and locked again. Registration names `name`,
// so it is refused, not misdirected, if another wallet is opened meanwhile.
static bool RecoverRestoreP2MR(const ExecutionContext& ctx, din::Json& result, const din::Json& params,
                               const std::string& name, const std::function<bool()>& rescan) {
    auto* p2mr = g_rpcRegistry.lookup("wallet.getnewp2mraddress");
    auto wallet_service = ctx.daemon ? std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet) : nullptr;
    if (!p2mr || !wallet_service) { result["p2mr_error"] = "P2MR address handler unavailable"; return false; }
    auto& mgr = wallet_service->get();
    ExecutionContext named = ctx;
    named.walletName = name;
    std::string password = params.isArray() && params.size() > 3 && params[3].isString() ? params[3].asString()
        : params.isObject() && params.isMember("password") && params["password"].isString()
            ? params["password"].asString() : std::string();
    struct ClearPassword { std::string& value; ~ClearPassword() { if (!value.empty()) OPENSSL_cleanse(value.data(), value.size()); } } clear{password};
    bool relock = false;  // unlocked here, only when an address must be registered
    bool covered = false;
    try {
        for (int rescans = 0;; ++rescans) {
            const auto state = ReadRestoreP2MRState(mgr, name);
            if (!state) { result["p2mr_error"] = "wallet_selection_changed"; break; }
            result["p2mr_addresses_recovered"] = static_cast<Json::UInt64>(state->window);
            const size_t needed = dinero::wallet::RestoreP2mrWindowNeeded(state->highest_used);
            if (rescan && state->window >= needed) { covered = true; break; }
            if (!rescan && state->window >= needed) break;
            const auto next = dinero::wallet::RestoreP2mrNextWindow(state->window, needed, rescans,
                                                                    RestoreP2MRMaxWidenings());
            if (!next) {
                result["p2mr_error"] = "P2MR addresses were checked up to index " + std::to_string(state->window) +
                                       " and more are in use; run a full rescan again to continue";
                break;
            }
            if (!relock && mgr.isWalletLocked()) {
                if (password.empty()) { result["p2mr_error"] = "wallet locked; unlock it to recover P2MR addresses"; break; }
                // Never try the restore's password on another wallet.
                if (mgr.current() != name) { result["p2mr_error"] = "wallet_selection_changed"; break; }
                mgr.unlockWallet(password, 0);
                relock = true;
            }
            size_t window = state->window;
            for (; window < *next; ++window) {
                din::Json p;
                p["account"] = 0; p["change"] = 0; p["address_index"] = static_cast<Json::UInt64>(window);
                p["leaf_index"] = 0; p["label"] = "";
                const auto issued = (*p2mr)(named, p);
                if (!issued.isMember("address")) {
                    result["p2mr_error"] = issued.isMember("error") ? issued["error"] : din::Json("unavailable");
                    break;
                }
            }
            result["p2mr_addresses_recovered"] = static_cast<Json::UInt64>(window);
            if (result.isMember("p2mr_error") || !rescan) break;
            // Not left unlocked through a rescan; unlocked again if needed.
            if (relock && mgr.current() == name) {
                LockRestoredWallet(mgr);
                relock = false;
            }
            if (!rescan()) { result["p2mr_error"] = "the rescan for further P2MR addresses failed"; break; }
        }
    } catch (const std::exception& e) {
        result["p2mr_error"] = e.what();
        covered = false;
    }
    // Only the restored wallet is locked again; if another is open now, the
    // restored one was closed (and so locked) when it was switched away from.
    if (relock && mgr.current() == name && !mgr.isWalletLocked()) {
        try {
            LockRestoredWallet(mgr);
        } catch (const std::exception& e) {
            dinero::g_logger.error(std::string("Restore could not lock the wallet again: ") + e.what());
            result["p2mr_error"] = "the wallet could not be locked again after recovering P2MR addresses";
            result["wallet_left_unlocked"] = true;
        }
    }
    return covered && !result.isMember("p2mr_error");
}

din::Json rpc_context_wallet_restore(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    bool rescan_requested = true;
    if (params.isObject() && params.isMember("rescan") && params["rescan"].isBool()) {
        rescan_requested = params["rescan"].asBool();
    }
    const bool from_open_wallet = params.isObject() && params.isMember("from_open_wallet") &&
                                  params["from_open_wallet"].isBool() && params["from_open_wallet"].asBool();

    // Same first-run window as wallet.createhd: while the node is still loading
    // its starting snapshot (or its height has not reached the base), refuse
    // before any effect, for rescan=true and rescan=false alike, so a restore
    // never changes the selected wallet against a placeholder chain height.
    if (const auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        source && source->WalletBirthPrecedesSnapshot(source->getBlockHeight())) {
        result["error"] = "The node is still loading its starting snapshot; wallet was not restored. Retry in a few minutes.";
        result["error_code"] = "snapshot_bootstrap_pending";
        result["retryable"] = true;
        return result;
    }

    // A restore changes the selected wallet/seed before its legacy rescan.
    // Refuse an unavailable historical source BEFORE those effects; returning
    // a warning after switching wallets leaves a new partial inventory active.
    // rescan=false remains an explicit key-import operation, never recovery.
    // v8.2.4 (#939): a full-archive v3 index has no legacy rescan. A restored
    // seed is recovered by the native v3 route instead: after the first
    // unlock it enrolls with a FULL historical replay (a restored identity
    // never has a sealed fresh birth), and Orchard account 0 is recovered
    // from the authenticated v3 source.
    bool native_v3_recovery = false;
    if (rescan_requested) {
        auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (!source) {
            result["error"] = "Chainstate service not available for wallet recovery";
            result["recovery_required"] = true;
            return result;
        }
        native_v3_recovery = source->HasFullArchiveWalletIndexV3();
        const auto selected = source->GetSyncSnapshot();
        auto* database = source->GetChainDB();
        const auto durable = database ? database->getTip() : dinero::StatusOr<dinero::TipInfo>(dinero::Status::Invalid);
        const bool from_snapshot = source->GetSnapshotWalletRecoveryBaseHeight() != 0 ||
                                   source->FullNodeStartedFromOrchardSnapshot();
        if (from_snapshot || !durable.ok() ||
            durable->height < 0 || uint32_t(durable->height) != selected.active_tip_height ||
            durable->hash != selected.active_tip_hash) {
            std::string refusal = "Snapshot-aware wallet recovery is required; existing wallet was not changed";
            if (from_snapshot)
                refusal += ". This node was started from a snapshot and does not have the older blocks that show this "
                           "wallet's coins. The coins are safe. " +
                           std::string(from_open_wallet ? "Make the new wallet" : "Restore the words") +
                           " on a node that was synced from the first block.";
            result["error"] = refusal;
            result["recovery_required"] = true;
            return result;
        }
        const auto readiness = native_v3_recovery ? RescanReadiness{true, {}, {}} : CheckRescanReadiness(source);
        if (!readiness.ok) {
            result["error"] = readiness.reason;
            if (!readiness.error_code.empty()) result["error_code"] = readiness.error_code;
            result["rescan_blocked"] = true;
            return result;
        }
    }

    // Lasting status of this restore (wallet/restore_recovery.h); recorded
    // for a recovering restore (rescan=true) only.
    std::optional<RunningRestore> running_restore;
    bool p2mr_unavailable = false;
    {
        // Exclusive creation owner (as wallet.createhd): no worker recovery or
        // other RPC may enroll or read the restored wallet until its file,
        // policy and gap-limit addresses exist. Released before any rescan.
        auto creation_owner = wallet_service->AcquireCreationOwner();
        result = dinero::rpc::RpcRestoreWallet(params, &wallet_service->get());
        if (!result.isMember("error") && rescan_requested && result.isMember("success") &&
            result["success"].asBool()) {
            auto& mgr = wallet_service->get();
            running_restore.emplace(mgr.current());
            // The restore gave the wallet a P2MR master of its own unless
            // P2MR keys sealed under another master were already there.
            p2mr_unavailable = mgr.getSetting(dinero::WalletManager::kRecoveredPqMasterSetting).empty();
            RecordRestoreRecovery(mgr, running_restore->name,
                                  {native_v3_recovery ? "native_v3" : "rescan", "in_progress", "",
                                   p2mr_unavailable});
        }
        if (!result.isMember("error")) {
            // The ordinary desktop restore also recovers Orchard account 0 on
            // every node type: the runtime worker continues it while unlocked.
            if (result.isMember("success") && result["success"].asBool())
                wallet_service->get().setSetting(
                    dinero::WalletManager::kOrchardAccount0RestorePendingSetting, "1");
            wallet_service->EnsureRuntimeWalletBindings();
            // P2MR keys come from the phrase too: register the first addresses
            // (the same look-ahead as for Taproot) before the rescan, so coins
            // already sent to them are found. Done while this restore still
            // owns wallet creation, so it can only act on the restored wallet.
            if (result.isMember("success") && result["success"].asBool() && !native_v3_recovery &&
                rescan_requested)
                RecoverRestoreP2MR(ctx, result, params, running_restore->name, nullptr);
        } else if (from_open_wallet) {
            // The wallet that was open may have been closed and opened again.
            wallet_service->EnsureRuntimeWalletBindings();
        }
    }

    if (result.isMember("success") && result["success"].asBool()) {
        result["orchard_account0_recovery"] = "automatic_after_unlock";
        if (!rescan_requested) {
            const auto source = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
            if (source && source->FullNodeStartedFromOrchardSnapshot())
                result["warning"] = "This node was started from a snapshot and does not have the older blocks, so it "
                                    "cannot show this wallet's public coins. The coins are safe. Restore the words on "
                                    "a node that was synced from the first block to see them.";
        }
        if (native_v3_recovery) {
            result["history_recovery"] = "native_v3_after_unlock";
        } else if (rescan_requested) {
            din::Json rescan_params(Json::arrayValue);
            rescan_params.append(0);
            din::Json rescan_result = rpc_context_wallet_rescanblockchain(ctx, rescan_params);
            if (rescan_result.isMember("error")) {
                result["warning"] = "Wallet restored, but blockchain rescan failed";
                result["rescan_success"] = false;
                result["rescan_error"] = rescan_result["error"];
            } else {
                result["rescan_success"] =
                    !rescan_result.isMember("success") ||
                    !rescan_result["success"].isBool() ||
                    rescan_result["success"].asBool();
                result["rescan"] = rescan_result;
            }
            // P2MR addresses past the first window: widen it while any
            // address near its end has history, rescanning after each.
            if (running_restore && result["rescan_success"].asBool() && !result.isMember("p2mr_error")) {
                const std::string& name = running_restore->name;
                RecoverRestoreP2MR(ctx, result, params, name, [&] {
                    if (wallet_service->get().current() != name) return false;
                    din::Json again(Json::arrayValue);
                    again.append(0);
                    return !rpc_context_wallet_rescanblockchain(ctx, again).isMember("error");
                });
            }
            if (running_restore) {
                // Read now: the master may have been issued after the restore
                // opened the wallet (by its first P2MR request).
                p2mr_unavailable = P2MRMasterMissing(wallet_service->get());
                std::optional<std::string> p2mr_error;
                if (result.isMember("p2mr_error"))
                    p2mr_error = result["p2mr_error"].isString() ? result["p2mr_error"].asString()
                                                                 : result["p2mr_error"].toStyledString();
                const bool rescan_failed = result.isMember("rescan_success") && !result["rescan_success"].asBool();
                std::string rescan_error;
                if (result.isMember("rescan_error"))
                    rescan_error = result["rescan_error"].isString() ? result["rescan_error"].asString()
                                                                     : result["rescan_error"].toStyledString();
                const auto finished = dinero::wallet::FinishRescanRestore(p2mr_unavailable, p2mr_error,
                                                                          rescan_failed, rescan_error);
                RecordRestoreRecovery(wallet_service->get(), running_restore->name, finished);
                result["restore_recovery"] = finished.state;
            }
        }
        result["birthday_height"] = wallet_service->get().getBirthdayHeight();
    }

    return result;
}

din::Json rpc_context_wallet_exportmnemonic(const ExecutionContext& ctx, const din::Json& params) {
    return rpc_context_wallet_exportseed(ctx, params);
}

/**
 * wallet.delete - Permanently remove a wallet
 *
 * Accepted parameter formats:
 * - Array: ["wallet_name"]
 * - Object: {"name":"wallet_name"}
 */
din::Json rpc_context_wallet_delete(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }

    std::string wallet_name;
    if (params.isArray()) {
        if (!params.empty() && params[0].isString()) {
            wallet_name = params[0].asString();
        }
    } else if (params.isObject()) {
        if (params.isMember("name") && params["name"].isString()) {
            wallet_name = params["name"].asString();
        } else if (params.isMember("wallet_name") && params["wallet_name"].isString()) {
            wallet_name = params["wallet_name"].asString();
        }
    }

    if (wallet_name.empty()) {
        result["error"] = "Usage: wallet.delete <wallet_name>";
        return result;
    }

    try {
        auto& mgr = wallet_service->get();
        if (!mgr.exists(wallet_name)) {
            result["error"] = "Wallet '" + wallet_name + "' not found";
            return result;
        }

        if (mgr.hasActiveWallet() && mgr.getCurrentWalletName() == wallet_name) {
            mgr.unload();
        }
        // Close the process-wide shielded note store if it is this wallet's,
        // so a later wallet under this name cannot be handed it.
        dinero::wallet::shielded_ops::ReleaseRuntimeStoreOfWallet(wallet_name);

        mgr.remove(wallet_name);
        result["success"] = true;
        result["wallet_name"] = wallet_name;
    } catch (const std::exception& e) {
        result["error"] = std::string("Failed to delete wallet: ") + e.what();
    }

    return result;
}

din::Json rpc_context_wallet_notarizebackup(const ExecutionContext& ctx, const din::Json& params) {
    (void)ctx;
    (void)params;
    din::Json result;
    result["error"]["code"] = -32601;
    result["error"]["message"] = "wallet.notarizebackup is not supported in this build";
    result["error"]["detail"] = "Create a backup with wallet.backup and notarize externally";
    return result;
}

din::Json rpc_context_wallet_scanutxos(const ExecutionContext& ctx, const din::Json& params) {
    // Compatibility shim:
    // - scanutxos "start" [start_height] [stop_height] -> rescanblockchain
    // - scanutxos "status" -> wallet scan status
    // - scanutxos "abort"  -> abortrescan
    if (!params.empty() && params[0].is<std::string>()) {
        const std::string action = params[0].as<std::string>();
        if (action == "abort") {
            din::Json empty_params(Json::arrayValue);
            return rpc_context_wallet_abortrescan(ctx, empty_params);
        }
        if (action == "status") {
            din::Json result;
            if (!ctx.daemon || !ctx.daemon->wallet) {
                result["error"] = "Wallet service not available";
                return result;
            }
            auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
            if (!wallet_service || !wallet_service->hasActiveWallet()) {
                result["error"] = "No active wallet";
                return result;
            }

            uint32_t chain_height = 0;
            if (ctx.daemon->chainstate) {
                auto chainstate = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
                if (chainstate) {
                    chain_height = chainstate->getBlockHeight();
                }
            }

            const auto status = wallet_service->get().GetScanStatus(chain_height);
            result["action"] = "status";
            result["is_scanning"] = status.is_scanning;
            result["scan_height"] = static_cast<Json::UInt>(status.scan_height);
            result["chain_height"] = static_cast<Json::UInt>(status.chain_height);
            result["progress"] = status.progress();
            result["synced"] = status.is_synced();
            return result;
        }
        if (action != "start") {
            din::Json result;
            result["error"] = "Usage: wallet.scanutxos [\"start\"|\"status\"|\"abort\"] [start_height] [stop_height]";
            return result;
        }

        din::Json rescan_params(Json::arrayValue);
        if (params.size() >= 2 && params[1].isInt()) {
            rescan_params.append(params[1]);
        }
        if (params.size() >= 3 && params[2].isInt()) {
            rescan_params.append(params[2]);
        }
        return rpc_context_wallet_rescanblockchain(ctx, rescan_params);
    }

    return rpc_context_wallet_rescanblockchain(ctx, params);
}

// Phase W.1.1: Import mnemonic and trigger rescan
din::Json rpc_context_wallet_importmnemonic(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    // Get wallet service from context
    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    // Get chainstate from context (needed for rescan)
    if (!ctx.daemon->chainstate) {
        result["error"] = "Chainstate service not available";
        return result;
    }

    bool rescan_requested = true;
    int rescan_start_height = 0;
    if (params.isObject() && params.isMember("rescan") && params["rescan"].isBool()) {
        rescan_requested = params["rescan"].asBool();
    }
    if (params.isObject() && params.isMember("birthday_height") && params["birthday_height"].isInt()) {
        rescan_start_height = std::max(0, params["birthday_height"].asInt());
    }

    if (rescan_requested) {
        auto chainstate_service = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (!chainstate_service) {
            result["error"] = "Chainstate service not available";
            return result;
        }
        const auto readiness = CheckRescanReadiness(chainstate_service);
        if (!readiness.ok) {
            result["success"] = false;
            result["error"] = readiness.reason;
            if (!readiness.error_code.empty()) result["error_code"] = readiness.error_code;
            result["rescan_blocked"] = true;
            result["hint"] = "Retry wallet.importmnemonic once chain activation failures stop, or import with rescan=false.";
            return result;
        }
    }

    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service) {
        result["error"] = "Failed to cast wallet service";
        return result;
    }
    if (wallet_service->hasActiveWallet() &&
        RefuseIfLegacyTransparentAddressMutation(ctx, wallet_service, result)) return result;
    dinero::WalletManager* wallet_manager = &wallet_service->get();

    din::Json import_params = params;
    if (import_params.isObject()) {
        import_params["rescan"] = false;
    }

    result = dinero::rpc::RpcImportMnemonic(import_params, wallet_manager,
                                           ctx.daemon->chainstate->GetChainDB());
    if (!result.isMember("error")) {
        wallet_service->EnsureRuntimeWalletBindings();
    }

    if (rescan_requested &&
        result.isMember("success") &&
        result["success"].isBool() &&
        result["success"].asBool()) {
        auto chainstate_service =
            std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if (!chainstate_service) {
            result["warning"] = "Mnemonic imported, but snapshot-aware wallet rescan could not access chainstate";
            result["rescan_success"] = false;
            result["rescan_error"] = "Chainstate service not available after mnemonic import";
            return result;
        }

        // A wallet imported AFTER an AssumeUTXO snapshot was loaded cannot
        // recover its pre-snapshot coins by replaying blocks: a snapshot node
        // deliberately has no transaction bodies below the base.  The startup
        // and LoadSnapshot hooks cover wallets that already exist, but not this
        // RPC ordering (snapshot first, mnemonic later).  Scan the configured
        // snapshot's UTXO section after the import has installed watch scripts,
        // then replay only the post-base blocks that actually exist.
        const uint32_t snapshot_recovery_base =
            chainstate_service->GetSnapshotWalletRecoveryBaseHeight();
        if (snapshot_recovery_base > 0) {
            const uint32_t base_height = snapshot_recovery_base;
            try {
                const int recorded = chainstate_service->RescanWalletFromSnapshotUTXOs(
                    *wallet_manager, base_height);
                if (recorded < 0) {
                    result["warning"] = "Mnemonic imported, but the active snapshot UTXO set could not be scanned";
                    result["rescan_success"] = false;
                    result["rescan_error"] =
                        "AssumeUTXO is active but no snapshot UTXO source is available";
                    result["snapshot_utxo_rescan"]["attempted"] = true;
                    result["snapshot_utxo_rescan"]["base_height"] = base_height;
                    result["snapshot_utxo_rescan"]["recorded"] = recorded;
                    return result;
                }

                result["snapshot_utxo_rescan"]["attempted"] = true;
                result["snapshot_utxo_rescan"]["base_height"] = base_height;
                result["snapshot_utxo_rescan"]["recorded"] = recorded;
                result["rescan_triggered"] = true;

                // rescanUtxoSet() persists the wallet watermark at the base.
                // Never send the block replay back through absent pre-base
                // bodies and risk clearing the snapshot-anchored rows it just
                // recovered. Preserve a later user-supplied birthday height.
                if (base_height < std::numeric_limits<uint32_t>::max()) {
                    rescan_start_height = std::max(
                        rescan_start_height,
                        static_cast<int>(base_height + 1));
                }
            } catch (const std::exception& e) {
                result["warning"] = "Mnemonic imported, but snapshot UTXO rescan failed";
                result["rescan_success"] = false;
                result["rescan_error"] = e.what();
                result["snapshot_utxo_rescan"]["attempted"] = true;
                result["snapshot_utxo_rescan"]["base_height"] = base_height;
                return result;
            }
        }

        const uint32_t current_height = chainstate_service->getBlockHeight();
        if (rescan_start_height > static_cast<int>(current_height)) {
            // Snapshot base equals the current tip: the UTXO-section scan above
            // completed the entire available range, so there are no post-base
            // blocks to replay. Do not turn that successful recovery into a
            // false "stop_height cannot be less than start_height" failure.
            result["rescan_success"] = true;
            result["rescan"]["start_height"] = rescan_start_height;
            result["rescan"]["stop_height"] = static_cast<Json::Int>(current_height);
            result["rescan"]["scanned_blocks"] = 0;
            result["rescan"]["complete"] = true;
            result["rescan"]["success"] = true;
            result["rescan"]["detail"] =
                "Snapshot UTXO scan complete; no post-base blocks require replay";
            return result;
        }

        din::Json rescan_params(Json::arrayValue);
        rescan_params.append(rescan_start_height);
        din::Json rescan_result = rpc_context_wallet_rescanblockchain(ctx, rescan_params);
        if (rescan_result.isMember("error")) {
            result["warning"] = "Mnemonic imported, but blockchain rescan failed";
            result["rescan_success"] = false;
            result["rescan_error"] = rescan_result["error"];
        } else {
            result["rescan_success"] =
                !rescan_result.isMember("success") ||
                !rescan_result["success"].isBool() ||
                rescan_result["success"].asBool();
            result["rescan"] = rescan_result;
        }
    }

    return result;
}

din::Json rpc_context_wallet_migratelegacysidecar(const ExecutionContext& ctx, const din::Json& params) {
    dinero::WalletManager* wallet_manager = nullptr;
    if (ctx.daemon && ctx.daemon->wallet) {
        wallet_manager = &ctx.daemon->wallet->get();
    }

    return dinero::rpc::RpcMigrateLegacySidecar(params, wallet_manager);
}

// ═══════════════════════════════════════════════════════════════════════════
// TAPROOT DESCRIPTOR IMPORT (BIP341 Compliant)
// ═══════════════════════════════════════════════════════════════════════════
// wallet.importtaprootdescriptor - Import tr(<hex-privkey>) with mandatory rescan
// This is the ONLY recovery-safe way to import single Taproot keys.
// ═══════════════════════════════════════════════════════════════════════════

din::Json rpc_context_wallet_importtaprootdescriptor(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    // Get wallet service from context
    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    // Get chainstate from context (needed for rescan)
    if (!ctx.daemon->chainstate) {
        result["error"] = "Chainstate service not available";
        return result;
    }

    // This import always rescans after persisting the key. A full-archive v3
    // index has no legacy block rescan source, so refuse before the key or
    // address is written, including while its wallet receipt is still Absent.
    if (ctx.daemon->chainstate->HasFullArchiveWalletIndexV3()) {
        result["error"] = "Taproot descriptor import requires a legacy block rescan unavailable on full-archive wallet index v3";
        result["error_code"] = "wallet_v3_descriptor_rescan_unavailable";
        result["success"] = false;
        return result;
    }

    // Get WalletManager from context
    auto& wallet_service = ctx.daemon->wallet;
    if (wallet_service->hasActiveWallet() &&
        RefuseIfLegacyTransparentAddressMutation(ctx, wallet_service, result)) return result;
    dinero::WalletManager* wallet_manager = &wallet_service->get();

    // Call the Taproot descriptor import implementation
    return dinero::rpc::RpcImportTaprootDescriptor(params, wallet_manager,
                                                  ctx.daemon->chainstate->GetChainDB());
}

// ═══════════════════════════════════════════════════════════════
// PHASE 1: DESCRIPTOR WALLET RPCs (Bitcoin Core Compatibility)
// ═══════════════════════════════════════════════════════════════

/**
 * wallet.listdescriptors - List active wallet descriptors
 */
din::Json rpc_context_wallet_listdescriptors(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    // Get wallet service from context
    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    // Get WalletManager from context
    auto& wallet_service = ctx.daemon->wallet;
    dinero::WalletManager* wallet_manager = &wallet_service->get();

    // Call the descriptor RPC implementation (din::Json is an alias for Json::Value)
    return dinero::rpc_wallet_listdescriptors(params, wallet_manager);
}

/**
 * wallet.getdescriptorinfo - Parse and analyze a descriptor string
 */
din::Json rpc_context_wallet_getdescriptorinfo(const ExecutionContext& ctx, const din::Json& params) {
    // Note: This RPC doesn't require a loaded wallet (descriptor-only operation)
    // Get wallet manager if available (optional)
    dinero::WalletManager* wallet_manager = nullptr;
    if (ctx.daemon && ctx.daemon->wallet) {
        wallet_manager = &ctx.daemon->wallet->get();
    }

    // Call the descriptor RPC implementation (din::Json is an alias for Json::Value)
    return dinero::rpc_wallet_getdescriptorinfo(params, wallet_manager);
}

/**
 * wallet.deriveaddresses - Derive addresses from a descriptor
 */
din::Json rpc_context_wallet_deriveaddresses(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    // Get wallet service from context
    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    // Get WalletManager from context
    auto& wallet_service = ctx.daemon->wallet;
    dinero::WalletManager* wallet_manager = &wallet_service->get();

    // Call the descriptor RPC implementation (din::Json is an alias for Json::Value)
    return dinero::rpc_wallet_deriveaddresses(params, wallet_manager);
}

/**
 * wallet.exportdescriptors - Export wallet descriptors for backup
 */
din::Json rpc_context_wallet_exportdescriptors(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    // Get wallet service from context
    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    // Get WalletManager from context
    auto& wallet_service = ctx.daemon->wallet;
    dinero::WalletManager* wallet_manager = &wallet_service->get();

    // Call the descriptor RPC implementation (din::Json is an alias for Json::Value)
    return dinero::rpc_wallet_exportdescriptors(params, wallet_manager);
}

/**
 * wallet.importdescriptors - Import descriptors for watch-only wallets
 */
din::Json rpc_context_wallet_importdescriptors(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    // Get wallet service from context
    if (!ctx.daemon || !ctx.daemon->wallet) {
        result["error"] = "Wallet service not available";
        return result;
    }

    // Get WalletManager from context
    auto& wallet_service = ctx.daemon->wallet;
    if (wallet_service->hasActiveWallet() &&
        RefuseIfLegacyTransparentAddressMutation(ctx, wallet_service, result)) return result;
    dinero::WalletManager* wallet_manager = &wallet_service->get();

    // Call the descriptor RPC implementation (din::Json is an alias for Json::Value)
    return dinero::rpc_wallet_importdescriptors(params, wallet_manager);
}

// ============================================================================
// wallet.consolidate — combine many small UTXOs of ONE script family (P2TR or
// P2MR) into a single fresh self output. Transparent only; no family mixing.
// Preview-by-default (dry_run); broadcast only when explicitly requested.
// Reuses the wallet.sendtoaddress filter/fee/build/sign/broadcast machinery.
// ============================================================================
din::Json rpc_context_wallet_consolidate(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;
    if (RefuseIfSafeMode(ctx, result)) return result;  // spec Fatal §3
    const auto log_debug = [&ctx](const std::string& msg) {
        if (ctx.logger) ctx.logger->debug(msg); else dinero::g_logger.debug(msg);
    };

    if (!ctx.daemon || !ctx.daemon->wallet) { result["ok"] = false; result["error"] = "Wallet service not available"; return result; }
    auto wallet_service = std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if (!wallet_service || !wallet_service->hasActiveWallet()) { result["ok"] = false; result["error"] = "No active wallet"; return result; }
    if (!ctx.daemon->chainstate) { result["ok"] = false; result["error"] = "Chainstate service not available"; return result; }
    auto chainstate_service = std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
    if (!chainstate_service || !chainstate_service->utxoIndex()) { result["ok"] = false; result["error"] = "UTXO index not available"; return result; }

    try {
        if (RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result)) { result["ok"] = false; return result; }
        const auto signing_identity=dinero::CaptureWalletSigningIdentity(wallet_service->get(),ctx.walletName);
        // RPC may pass the options object directly OR wrapped in a single-element
        // array (params == [ {...} ]). Normalize to the effective options object.
        const din::Json& args = (params.isArray() && !params.empty() && params[0].isObject())
                                    ? params[0] : params;
        const auto getStr = [&](const char* k, const std::string& d) {
            return (args.isObject() && args.isMember(k) && args[k].isString()) ? args[k].asString() : d; };
        const auto getInt = [&](const char* k, int d) {
            return (args.isObject() && args.isMember(k) && args[k].isNumeric()) ? args[k].asInt() : d; };
        const auto getBool = [&](const char* k, bool d) {
            return (args.isObject() && args.isMember(k) && args[k].isBool()) ? args[k].asBool() : d; };
        const auto getDbl = [&](const char* k, double d) {
            return (args.isObject() && args.isMember(k) && args[k].isNumeric()) ? args[k].asDouble() : d; };

        std::string address_type = getStr("address_type", "auto");
        std::transform(address_type.begin(), address_type.end(), address_type.begin(), ::tolower);
        int    max_inputs        = getInt("max_inputs", 100);
        int    min_conf          = getInt("min_confirmations", 6);
        bool   include_unconf    = getBool("include_unconfirmed", false);
        double max_fee_percent   = getDbl("max_fee_percent", 1.0);
        double max_fee_din       = getDbl("max_fee_din", 1.0);
        bool   dry_run           = getBool("dry_run", true);
        bool   broadcast         = getBool("broadcast", false);
        if (max_inputs < 1)   max_inputs = 1;
        if (max_inputs > 500) max_inputs = 500;   // policy-safe cap

        if (address_type == "shielded") {
            result["ok"] = false; result["error"] = "shielded consolidation not supported in v7"; return result;
        }

        // Resolve fee_rate (una/vB): explicit numeric, else mempool estimate, else min-relay floor.
        double fee_rate = 0.0;
        if (args.isObject() && args.isMember("fee_rate") && args["fee_rate"].isNumeric())
            fee_rate = args["fee_rate"].asDouble();
        if (fee_rate <= 0.0 && ctx.daemon->mempool) {
            auto mps = std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool);
            if (mps) {
                auto fe = mps->getFeeEstimator();
                if (fe) {
                    auto est = fe->estimateFee(dinero::policy::FeeTarget::NORMAL);
                    if (est.is_sufficient_data && est.fee_rate > 0)
                        fee_rate = static_cast<double>(est.fee_rate) / 1000.0;
                }
            }
        }
        if (fee_rate <= 0.0) fee_rate = 1.0;

        // Let the wallet worker catch up to the tip so the UTXO table isn't stale.
        {
            const uint32_t tip = chainstate_service->getBlockHeight();
            wallet_service->get().WaitForHeight(tip, std::chrono::milliseconds(5000));
        }

        // Gather + filter eligible UTXOs (same chain as wallet.sendtoaddress).
        const int floor_conf = include_unconf ? 0 : min_conf;
        auto raw = wallet_service->get().listUnspentUTXOs(floor_conf, 9999999);
        auto mps = std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool);

        const auto reserved = raw.empty() ? std::set<std::string>{} : ReservedCoins(wallet_service->get());
        std::vector<dinero::WalletManager::WalletUTXO> eligible;
        for (const auto& u : raw) {
            if (!u.spendable || !u.is_mature || u.is_confidential) continue;
            if (u.derivation_path.empty() || u.script_pubkey.empty()) continue;
            if (reserved.contains(u.txid + ":" + std::to_string(u.vout))) continue;
            if (mps) {
                OutPoint op(dinero::TxId(dinero::uint256::FromHexUnsafe(u.txid)), u.vout);
                if (mps->mempool().isOutputSpentInMempool(op)) continue;
            }
            std::string reason;
            if (!WalletUtxoIsPresentInLiveUtreexoForest(u, chainstate_service, &reason)) continue;
            eligible.push_back(u);
        }

        // Partition by script family.
        const auto isP2TR = [](const std::string& s){ return s.size()==68 && s.rfind("5120",0)==0; };
        const auto isP2MR = [](const std::string& s){ return s.size()==68 && s.rfind("5320",0)==0; };
        std::vector<dinero::WalletManager::WalletUTXO> p2tr, p2mr;
        for (const auto& u : eligible) {
            if (isP2TR(u.script_pubkey)) p2tr.push_back(u);
            else if (isP2MR(u.script_pubkey)) p2mr.push_back(u);
        }

        // Choose target family (auto → larger pool; tie → p2tr).
        std::string family;
        std::vector<dinero::WalletManager::WalletUTXO>* pool = nullptr;
        if (address_type == "p2mr") { family = "p2mr"; pool = &p2mr; }
        else if (address_type == "p2tr" || address_type == "taproot") { family = "p2tr"; pool = &p2tr; }
        else { if (p2mr.size() > p2tr.size()) { family = "p2mr"; pool = &p2mr; } else { family = "p2tr"; pool = &p2tr; } }
        result["address_family"] = family;

        // No-op cases.
        if (pool->size() == 0) {
            result["ok"] = true; result["dry_run"] = dry_run; result["selected_inputs"] = 0;
            result["reason"] = "no eligible UTXOs in family"; result["txid"] = din::Json(Json::nullValue); return result;
        }
        if (pool->size() == 1) {
            result["ok"] = true; result["dry_run"] = dry_run; result["selected_inputs"] = 0;
            result["reason"] = "nothing to consolidate"; result["txid"] = din::Json(Json::nullValue); return result;
        }

        // Select up to max_inputs, smallest-value-first (sweep the most dust per tx).
        std::sort(pool->begin(), pool->end(),
                  [](const dinero::WalletManager::WalletUTXO& a, const dinero::WalletManager::WalletUTXO& b){
                      return a.amount_una < b.amount_una; });
        size_t take = std::min<size_t>(pool->size(), static_cast<size_t>(max_inputs));
        while (take > 0 && dinero::CoinSelector::EstimateSerializedSize(take, 1, family == "p2mr" ? take : 0) >
                dinero::CoinSelector::MAX_PAYMENT_BYTES) --take;
        std::vector<dinero::WalletManager::WalletUTXO> selected(pool->begin(), pool->begin() + take);

        int64_t total_una = 0;
        for (const auto& u : selected) total_una += static_cast<int64_t>(u.amount_una);

        // Single output, no change: fee from the builder's own size/fee math.
        const size_t n_in   = selected.size();
        const size_t n_p2mr = (family == "p2mr") ? n_in : 0;
        const size_t vsize  = dinero::UnsignedTxBuilder::EstimateTransactionSize(n_in, 1, n_p2mr);
        // A small FIXED margin keeps the fee above min-relay. It must NOT scale with fee_rate:
        // it would reach the 546-una dust threshold and arm a 2nd, dust change output.
        const int64_t fee_una = static_cast<int64_t>(
            dinero::UnsignedTxBuilder::CalculateFee(vsize, static_cast<uint64_t>(fee_rate)))
            + 10;
        const int64_t output_una = total_una - fee_una;
        const double  fee_din = static_cast<double>(fee_una) / 1e8;

        if (output_una <= static_cast<int64_t>(dinero::UnsignedTxBuilder::DUST_THRESHOLD)) {
            result["ok"] = false; result["dry_run"] = dry_run; result["fee_ok"] = false;
            result["reason"] = "consolidation output below dust after fee";
            result["selected_inputs"] = static_cast<int>(n_in);
            result["input_value"] = static_cast<double>(total_una) / 1e8;
            result["estimated_fee"] = fee_din; return result;
        }

        // Fee sanity gate: reject if fee > percent-of-value OR > absolute DIN cap (both modes).
        const double pct = (total_una > 0) ? (100.0 * static_cast<double>(fee_una) / static_cast<double>(total_una)) : 0.0;
        const bool gate_abs = fee_din > max_fee_din;
        const bool gate_pct = pct > max_fee_percent;
        if (gate_abs || gate_pct) {
            std::ostringstream r;
            if (gate_abs) r << "fee " << fee_din << " DIN exceeds max_fee_din " << max_fee_din;
            else          r << "fee " << pct << "% exceeds max_fee_percent " << max_fee_percent;
            result["ok"] = false; result["dry_run"] = dry_run; result["fee_ok"] = false; result["reason"] = r.str();
            result["selected_inputs"] = static_cast<int>(n_in);
            result["input_value"] = static_cast<double>(total_una) / 1e8;
            result["estimated_fee"] = fee_din; return result;
        }

        // Fresh self destination of the target family.
        std::string dest, derive_err;
        {
            din::Json ap(Json::arrayValue);
            ap.append((family == "p2mr") ? std::string("p2mr") : std::string("taproot"));
            ap.append(std::string("consolidate"));
            auto* gh = g_rpcRegistry.lookup("wallet.getnewaddress");
            if (!gh) { result["ok"] = false; result["error"] = "wallet.getnewaddress handler not registered"; return result; }
            din::Json ar = (*gh)(ctx, ap);
            if (ar.isMember("address") && ar["address"].isString()) dest = ar["address"].asString();
            if (dest.empty() && ar.isMember("error") && ar["error"].isString()) derive_err = ar["error"].asString();
        }
        if (dest.empty()) {
            result["ok"] = false;
            result["error"] = derive_err.empty() ? "Failed to derive consolidation address" : derive_err;
            return result;
        }

        // Dry-run: return the plan, no signing.
        if (dry_run) {
            result["ok"] = true; result["dry_run"] = true;
            result["selected_inputs"] = static_cast<int>(n_in);
            result["input_value"]   = static_cast<double>(total_una) / 1e8;
            result["estimated_fee"] = fee_din;
            result["output_value"]  = static_cast<double>(output_una) / 1e8;
            result["destination"]   = dest;
            result["fee_ok"]        = true;
            result["txid"]  = din::Json(Json::nullValue);
            result["rawtx"] = din::Json(Json::nullValue);
            return result;
        }

        // Execution requires an unlocked wallet (dry-run above never needs keys).
        if (wallet_service->get().isWalletLocked()) {
            result["ok"] = false; result["error"] = "Wallet is locked. Use wallet.unlock first."; return result;
        }

        // Convert selected UTXOs to canonical builder inputs.
        std::vector<dinero::CanonicalWalletUTXO> cins;
        for (const auto& u : selected) {
            dinero::CanonicalWalletUTXO c;
            c.txid = dinero::uint256::FromHexUnsafe(u.txid);
            c.vout = u.vout;
            c.value = dinero::AmountUna::Una(u.amount_una);
            c.path = u.derivation_path;
            c.height = u.height;
            c.is_coinbase = u.is_coinbase;
            c.spk.reserve(u.script_pubkey.size() / 2);
            for (size_t i = 0; i + 1 < u.script_pubkey.size(); i += 2)
                c.spk.push_back(static_cast<uint8_t>(std::stoi(u.script_pubkey.substr(i, 2), nullptr, 16)));
            cins.push_back(std::move(c));
        }

        // Single output = total - fee; change_address = dest catches any residual (≈0).
        dinero::BuildOptions bo;
        bo.fee_rate = static_cast<uint64_t>(fee_rate);
        bo.enable_rbf = true;
        bo.change_address = dest;
        std::vector<dinero::TxOutputRequest> outs;
        outs.push_back(dinero::TxOutputRequest(dest, static_cast<uint64_t>(output_una)));

        auto br = dinero::UnsignedTxBuilder::Build(cins, outs, bo);
        if (!br.success) { result["ok"] = false; result["error"] = "Failed to build transaction: " + br.error; return result; }

        if (RefuseIfLegacyTransparentSpendUnavailable(ctx, wallet_service, result)) { result["ok"] = false; return result; }
        auto sr=dinero::SignWalletTransaction(wallet_service->get(),signing_identity,br.unsigned_tx);
        if (!sr.success) { result["ok"] = false; result["error"] = "Failed to sign transaction: " + sr.error; return result; }

        const dinero::Transaction& stx = sr.signed_tx.tx;
        const std::string out_txid = stx.GetTxid().AsUint256().GetHex();

        result["ok"] = true;
        result["dry_run"] = false;
        result["address_family"] = family;
        result["selected_inputs"] = static_cast<int>(n_in);
        result["input_value"]  = static_cast<double>(total_una) / 1e8;
        // Real on-chain fee = inputs - output = fee_una; matches dry-run's estimated_fee.
        result["fee"]          = fee_din;
        result["output_value"] = static_cast<double>(output_una) / 1e8;

        if (broadcast) {
            if (!mps) { result["ok"] = false; result["error"] = "Mempool service unavailable"; return result; }
            auto submit = mps->mempool().submitTransaction(stx, "rpc:wallet.consolidate", true);
            result["broadcast"] = true;
            result["accepted"] = submit.accepted();
            if (submit.rejected()) {
                result["ok"] = false;
                result["reject_code"] = TxRejectCodeToString(submit.code);
                result["reject_reason"] = submit.message;
                result["txid"] = din::Json(Json::nullValue);
                return result;
            }
            result["txid"]  = out_txid;
            result["rawtx"] = din::Json(Json::nullValue);
        } else {
            result["broadcast"] = false;
            result["txid"]  = din::Json(Json::nullValue);
            result["rawtx"] = stx.SerializeHex(true);
        }
        return result;

    } catch (const std::exception& e) {
        result["ok"] = false; result["error"] = std::string("consolidate failed: ") + e.what(); return result;
    }
}

// ═══════════════════════════════════════════════════════════════
// REGISTRATION FUNCTION
// ═══════════════════════════════════════════════════════════════

extern RpcRegistry g_rpcRegistry;

din::Json rpc_context_wallet_listpendingpayments(const ExecutionContext& ctx,const din::Json&) {
    din::Json result;
    try {
        if(!ctx.daemon || !ctx.daemon->wallet)throw std::runtime_error("Wallet service unavailable");
        auto service=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        if(!service)throw std::runtime_error("Wallet service unavailable");
        auto& wallet=service->get();auto lease=wallet.AcquireDatabaseLease();
        if(lease->WalletName().empty() || (!ctx.walletName.empty() && ctx.walletName!=lease->WalletName()))
            throw std::runtime_error("Selected wallet does not match payment request");
        const auto payments=wallet.getPendingPayments();
        result["payments"]=din::arr();
        for(const auto& p:payments) {
            din::Json row;row["txid"]=p.txid;row["hex"]=util::hex(p.signed_body);row["address"]=p.intent.address;
            row["amount_una"]=static_cast<din::Json::UInt64>(p.intent.amount_una);row["fee_una"]=static_cast<din::Json::UInt64>(p.fee_una);
            row["recipients"] = din::arr();
            uint64_t total = p.intent.amount_una;
            din::Json primary;primary["address"] = p.intent.address;
            primary["amount_una"] = static_cast<din::Json::UInt64>(p.intent.amount_una);row["recipients"].append(primary);
            for (const auto& recipient : p.intent.additional_recipients) {
                din::Json item;item["address"] = recipient.address;item["amount_una"] = static_cast<din::Json::UInt64>(recipient.amount_una);
                row["recipients"].append(item);total += recipient.amount_una;
            }
            row["total_amount_una"] = static_cast<din::Json::UInt64>(total);
            if (p.intent.request) {
                // getPendingPayments authenticated the full request and body.
                // This is retained intent, not vault/pool authorization or delivery.
                const auto& request = *p.intent.request;
                din::Json binding;
                switch (request.domain) {
                    case dinero::PendingPaymentRequestDomain::VaultWithdrawal:
                        binding["domain"]="vault_withdrawal";break;
                    case dinero::PendingPaymentRequestDomain::PoolPayout:
                        binding["domain"]="pool_payout";break;
                    case dinero::PendingPaymentRequestDomain::SwapFunding:
                        binding["domain"]="swap_funding";break;
                    default:throw std::runtime_error("Retained payment request domain invalid");
                }
                binding["owner"] = util::hex(std::vector<uint8_t>(request.owner.begin(), request.owner.end()));
                binding["id"] = util::hex(std::vector<uint8_t>(request.id.begin(), request.id.end()));
                binding["fee_rate_hint"] = static_cast<din::Json::UInt64>(request.fee_rate_hint);
                binding["maximum_fee_una"] = static_cast<din::Json::UInt64>(request.maximum_fee_una);
                binding["audit_context"] = request.audit_context;
                if(!request.pool_origins.empty()) {
                    binding["pool_origins"]=din::Json(Json::arrayValue);
                    for(const auto& origin:request.pool_origins)
                        binding["pool_origins"].append(util::hex(std::vector<uint8_t>(origin.begin(),origin.end())));
                }
                row["request"] = std::move(binding);
            }
            row["label"]=p.intent.label;row["created_at"]=static_cast<din::Json::Int64>(p.created_at);row["state"]="retained";
            row["inputs"]=din::arr();
            for(const auto& in:p.inputs){din::Json coin;coin["txid"]=in.txid;coin["vout"]=in.vout;coin["amount_una"]=static_cast<din::Json::UInt64>(in.amount_una);row["inputs"].append(coin);}
            result["payments"].append(row);
        }
        result["note"]="Retained wallet-created payments; not a mempool or confirmation report. Earlier untracked payments are not included.";
    } catch(const std::exception& e){result=din::Json();result["error"]=e.what();}
    return result;
}

void registerWalletMethodsContext() {
    RegisterOrchardAccountRpc();
    g_rpcRegistry.registerHandler("wallet.listpendingpayments",rpc_context_wallet_listpendingpayments,RegisterMode::Overwrite,"context-aware");
    // Core wallet methods (fully implemented)
    g_rpcRegistry.registerHandler("wallet.getbalance",
                                 rpc_context_wallet_getbalance,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("getbalance", "wallet.getbalance");
    g_rpcRegistry.registerAlias("wallet.gettotalbalance", "wallet.getbalance");
    g_rpcRegistry.registerAlias("gettotalbalance", "wallet.getbalance");

    // Phase 35.1: Wallet introspection (read-only)
    g_rpcRegistry.registerHandler("wallet.getwalletinfo",
                                 rpc_context_wallet_getwalletinfo,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("getwalletinfo", "wallet.getwalletinfo");
    g_rpcRegistry.registerHandler("wallet.getrestorestatus",
                                 rpc_context_wallet_getrestorestatus,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.snapshot",
                                 rpc_context_wallet_snapshot,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("wallet.getsnapshot", "wallet.snapshot");

    // Phase 35.1: Fee introspection (read-only wrapper)
    g_rpcRegistry.registerHandler("wallet.estimatefee",
                                 rpc_context_wallet_estimatefee,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("estimatefee", "wallet.estimatefee");

    g_rpcRegistry.registerHandler("wallet.getnewaddress",
                                 rpc_context_wallet_getnewaddress,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("getnewaddress", "wallet.getnewaddress");
    g_rpcRegistry.registerHandler("wallet.setreceivepolicy",
                                 rpc_context_wallet_setreceivepolicy,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerHandler("wallet.getreceivepolicy",
                                 rpc_context_wallet_getreceivepolicy,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.listaddresses",
                                 rpc_context_wallet_listaddresses,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.listunspent",
                                 rpc_context_wallet_listunspent,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("listunspent", "wallet.listunspent");

    g_rpcRegistry.registerHandler("wallet.lockunspent",
                                 rpc_context_wallet_lockunspent,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.abandontransaction",
                                 rpc_context_wallet_abandontransaction,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.getinfo",
                                 rpc_context_wallet_getinfo,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.validateaddress",
                                 rpc_context_wallet_validateaddress,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    // Security methods
    g_rpcRegistry.registerHandler("wallet.lock",
                                 rpc_context_wallet_lock,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.unlock",
                                 rpc_context_wallet_unlock,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.encrypt",
                                 rpc_context_wallet_encrypt,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.passphrasechange",
                                 rpc_context_wallet_passphrasechange,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    // Transaction methods (Phase 33.4: Full wallet activation)
    g_rpcRegistry.registerHandler("wallet.sendtoaddress",
                                 rpc_context_wallet_sendtoaddress,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("sendtoaddress", "wallet.sendtoaddress");

    g_rpcRegistry.registerHandler("wallet.consolidate",
                                 rpc_context_wallet_consolidate,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("consolidate", "wallet.consolidate");

    g_rpcRegistry.registerHandler("wallet.sendmany",
                                 rpc_context_wallet_sendmany,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("sendmany", "wallet.sendmany");

    // Utreexo extension (Dinero-specific)
    g_rpcRegistry.registerHandler("wallet.utxoproof",
                                 rpc_context_wallet_utxoproof,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerHandler("wallet.verifyutxoproof",
                                 rpc_context_wallet_verifyutxoproof,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerHandler("wallet.validatestatelessbalance",
                                 rpc_context_wallet_validatestatelessbalance,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerHandler("wallet.getproofbundle",
                                 rpc_context_wallet_getproofbundle,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerHandler("wallet.proofstatus",
                                 rpc_context_wallet_proofstatus,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.listtransactions",
                                 rpc_context_wallet_listtransactions,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("listtransactions", "wallet.listtransactions");

    g_rpcRegistry.registerHandler("wallet.gettransaction",
                                 rpc_context_wallet_gettransaction,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("gettransaction", "wallet.gettransaction");

    // Backup and maintenance
    g_rpcRegistry.registerHandler("wallet.backup",
                                 rpc_context_wallet_backup,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.deriveaddress",
                                 rpc_context_wallet_deriveaddress,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.dumpprivkey",
                                 rpc_context_wallet_dumpprivkey,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    // PSBT methods
    g_rpcRegistry.registerHandler("wallet.createfundedpsbt",
                                 rpc_context_wallet_createfundedpsbt,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.processpsbt",
                                 rpc_context_wallet_processpsbt,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.finalizepsbt",
                                 rpc_context_wallet_finalizepsbt,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.combinepsbt",
                                 rpc_context_wallet_combinepsbt,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    // Raw transaction methods
    g_rpcRegistry.registerHandler("wallet.createrawtransaction",
                                 rpc_context_wallet_createrawtransaction,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.signrawtransaction",
                                 rpc_context_wallet_signrawtransaction,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.decoderawtransaction",
                                 rpc_context_wallet_decoderawtransaction,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.getrawtransaction",
                                 rpc_context_wallet_getrawtransaction,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.sendrawtransaction",
                                 rpc_context_wallet_sendrawtransaction,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.recordsend",
                                 rpc_context_wallet_recordsend,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    // Import/Export methods
    g_rpcRegistry.registerHandler("wallet.importprivkey",
                                 rpc_context_wallet_importprivkey,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.dumpwallet",
                                 rpc_context_wallet_dumpwallet,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.exportseed",
                                 rpc_context_wallet_exportseed,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.acknowledgeseedbackup",
                                 rpc_context_wallet_acknowledgeseedbackup,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.importwallet",
                                 rpc_context_wallet_importwallet,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.exportcsv",
                                 rpc_context_wallet_exportcsv,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    // Label methods
    g_rpcRegistry.registerHandler("wallet.setlabel",
                                 rpc_context_wallet_setlabel,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.getlabel",
                                 rpc_context_wallet_getlabel,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    // Wallet management methods
    g_rpcRegistry.registerHandler("wallet.listwallets",
                                 rpc_context_wallet_listwallets,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.recovertransparentfromsnapshot",
                                 rpc_context_wallet_recoversnapshot,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.open",
                                 rpc_context_wallet_open,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.unload",
                                 rpc_context_wallet_unload,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.rename",
                                 rpc_context_wallet_rename,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    // Utility methods
    g_rpcRegistry.registerHandler("wallet.rescan",
                                 rpc_context_wallet_rescan,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.rescanblockchain",
                                 rpc_context_wallet_rescanblockchain,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.abortrescan",
                                 rpc_context_wallet_abortrescan,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.signpsbt",
                                 rpc_context_wallet_signpsbt,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.settxfee",
                                 rpc_context_wallet_settxfee,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.listaddresseswithbalances",
                                 rpc_context_wallet_listaddresseswithbalances,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.generateqrcode",
                                 rpc_context_wallet_generateqrcode,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.createhd",
                                 rpc_context_wallet_createhd,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.restore",
                                 rpc_context_wallet_restore,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.exportmnemonic",
                                 rpc_context_wallet_exportmnemonic,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.delete",
                                 rpc_context_wallet_delete,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("wallet.remove", "wallet.delete");

    // Phase W.1.1: Import mnemonic and trigger rescan
    g_rpcRegistry.registerHandler("wallet.importmnemonic",
                                 rpc_context_wallet_importmnemonic,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.migratelegacysidecar",
                                 rpc_context_wallet_migratelegacysidecar,
                                 RegisterMode::Overwrite,
                                 "context-aware");
    g_rpcRegistry.registerAlias("wallet.migrate_sidecar_to_db", "wallet.migratelegacysidecar");

    // Taproot descriptor import with mandatory rescan (BIP341)
    g_rpcRegistry.registerHandler("wallet.importtaprootdescriptor",
                                 rpc_context_wallet_importtaprootdescriptor,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.notarizebackup",
                                 rpc_context_wallet_notarizebackup,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.scanutxos",
                                 rpc_context_wallet_scanutxos,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    // Phase 1: Descriptor wallet RPCs (Bitcoin Core compatibility)
    g_rpcRegistry.registerHandler("wallet.listdescriptors",
                                 rpc_context_wallet_listdescriptors,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.getdescriptorinfo",
                                 rpc_context_wallet_getdescriptorinfo,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.deriveaddresses",
                                 rpc_context_wallet_deriveaddresses,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.exportdescriptors",
                                 rpc_context_wallet_exportdescriptors,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    g_rpcRegistry.registerHandler("wallet.importdescriptors",
                                 rpc_context_wallet_importdescriptors,
                                 RegisterMode::Overwrite,
                                 "context-aware");

    dinero::g_logger.info("[RPC Context] ✅ 48 wallet context-aware handlers registered (including 5 descriptor RPCs)");
}
