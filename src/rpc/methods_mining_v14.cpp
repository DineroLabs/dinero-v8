#include "daemon/orchard_network_block.h"
/**
 * v0.14.0.4: Mining RPC Interface (getblocktemplate, submitblock)
 *
 * Purpose: Dinero RPC plumbing for block assembly and submission.
 *          Delegates to BlockAssembler::CreateNewBlock() for CPFP-aware selection.
 *          RPC is plumbing, not economics.
 *
 * v0.14.0.4 Changes:
 * ✅ Configure Utreexo forest and UTXO provider for BlockAssembler
 * ✅ Return proper target computed from bits (not hardcoded zeros)
 * ✅ Return utreexocommitment field for external miners
 * ✅ Add rules array with utreexo support flag
 *
 * Exit Criteria:
 * ✅ getblocktemplate calls BlockAssembler::CreateNewBlock()
 * ✅ Returns Dinero-native JSON with Utreexo commitment
 * ✅ submitblock validates and accepts blocks
 * ✅ External miners receive complete data for valid block construction
 * ✅ No CPFP recalculation (delegated to BlockAssembler)
 * ✅ No mempool policy changes
 * ✅ No fee logic alterations
 */

#include "din_json.h"
#include "rpc/orchard_job_retry.h"
#include "util/hex.h"
#include "rpc/rpc_registry.h"
#include "rpc/gbt_template_time.h"
#include "consensus/state_commitment.h"
#include "consensus/merkle_root.h"
#include "rpc/longpoll_notifier.h"  // Server-side long-poll for getblocktemplate
#include "daemon/daemon_context.h"
#include "daemon/config.h"
#include "daemon/services/chainstate_service.h"
#include "daemon/services/config_service.h"
#include "daemon/services/mempool_service.h"
#include "daemon/services/p2p_service.h"
#include "mining/block_assembler.h"
#include "mining/mining_readiness.h"
#include "mining/miner.h"  // v0.14.0.4: For DineroPoW::BitsToTargetHex
#include "consensus/adapters/wallet_utxo_adapter.h"  // v2.2.0: UTXO adapter
#include "consensus/utreexo_activation.h"  // Activation height source of truth
#include "consensus/orchard_profile.h"
#include "consensus/chainparams.h"  // For network-aware template safety defaults
#include "daemon/block_acceptor.h"
#include "common/logger.h"
#include "storage/chain_db.h"
#include "primitives/block.h"
#include "primitives/uint256.h"  // Phase M.0: uint256 type
#include "wallet/transaction.h"
#include <memory>
#include <sstream>
#include <iomanip>
#include <mutex>
#include <deque>
#include <chrono>
#include <algorithm>
#include <unordered_set>

using dinero::uint256;  // Phase M.0: Make uint256 available without namespace prefix
#include <ctime>

// ============================================================================
// Template tracking for submitblock coinbase-modification guard
// ============================================================================
// Daemon owns the coinbase (stratum-like). Miners must use coinbasetxn exactly.
// If a miner modifies the coinbase (e.g. extranonce), the utreexo commitment
// changes and the block is rejected. This guard catches that early with a
// clear error instead of the confusing "bad-utreexo-root".
// ============================================================================
struct MiningTemplate {
    std::string utreexo_root_hex;   // GetHex() display format
    std::string coinbase_txid_hex;  // GetHex() display format
    uint32_t height;
};

static std::mutex g_template_mutex;
static std::deque<MiningTemplate> g_recent_templates;
static constexpr size_t MAX_RECENT_TEMPLATES = 10;

namespace {

void InvalidateMiningJobsForSafety();

void PopulateTemplateSafetyError(din::Json& result, const dinero::mining::MiningReadiness& decision) {
    result["code"] = "mining-safety-gate";
    result["safe_to_mine"] = decision.ready;
    result["reason"] = decision.reason_code;
    result["error"] = decision.message;

    din::Json safety;
    safety["safe_to_mine"] = decision.ready;
    safety["reason"] = decision.reason_code;
    safety["p2p_running"] = decision.p2p_running;
    safety["pause_if_ahead_of_network_view"] = decision.pause_if_ahead_of_network_view;
    if (decision.peer_count >= 0) {
        safety["peer_count"] = static_cast<int64_t>(decision.peer_count);
    }
    if (decision.min_peers >= 0) {
        safety["min_peers"] = static_cast<int64_t>(decision.min_peers);
    }
    if (decision.local_height >= 0) {
        safety["local_height"] = static_cast<int64_t>(decision.local_height);
    }
    if (decision.network_height_estimate >= 0) {
        safety["network_height_estimate"] = static_cast<int64_t>(decision.network_height_estimate);
    }
    if (decision.peer_best_height >= 0) {
        safety["peer_best_height"] = static_cast<int64_t>(decision.peer_best_height);
    }
    if (decision.peer_median_height >= 0) {
        safety["peer_median_height"] = static_cast<int64_t>(decision.peer_median_height);
    }
    if (decision.max_tip_lag >= 0) {
        safety["max_tip_lag"] = static_cast<int64_t>(decision.max_tip_lag);
    }
    if (decision.max_tip_ahead >= 0) {
        safety["max_tip_ahead"] = static_cast<int64_t>(decision.max_tip_ahead);
    }
    if (decision.peer_freshest_age_seconds >= 0) {
        safety["peer_freshest_age_seconds"] = static_cast<int64_t>(decision.peer_freshest_age_seconds);
    }
    if (decision.max_peer_staleness_seconds >= 0) {
        safety["max_peer_staleness_seconds"] = static_cast<int64_t>(decision.max_peer_staleness_seconds);
    }
    safety["is_initial_block_download"] = decision.is_ibd;
    result["mining_safety"] = safety;
}

}  // namespace

// ============================================================================
// v0.14.0.3: getblocktemplate RPC
// ============================================================================

/**
 * getblocktemplate - Get block template for mining
 *
 * Dinero block template with native Utreexo support.
 * Delegates to BlockAssembler::CreateNewBlock() for CPFP-aware transaction selection.
 *
 * Usage:
 *   getblocktemplate '{"address":"din1q...","exclude_txids":["<64 hex txid>"]}'
 *
 * exclude_txids is optional (at most 10000 IDs). Exclusions and transparent
 * descendants affect only this template; transactions remain in the mempool.
 *
 * Returns:
 *   {
 *     "version": 1,
 *     "previousblockhash": "...",
 *     "transactions": [...],
 *     "coinbasevalue": 10000000000,
 *     "target": "...",
 *     "bits": "1d00ffff",
 *     "mintime": 1234567890,
 *     "curtime": 1234567890,
 *     "height": 12345
 *   }
 */
din::Json rpc_getblocktemplate_v14(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    // Get services
    if (!ctx.daemon) {
        result["error"] = "DaemonContext not available";
        return result;
    }

    auto chainstate = std::dynamic_pointer_cast<::dinero::ChainstateService>(ctx.daemon->chainstate);
    if (!chainstate) {
        result["error"] = "Chainstate service not available";
        return result;
    }

    auto mempool_service = std::dynamic_pointer_cast<::dinero::MempoolService>(ctx.daemon->mempool);
    if (!mempool_service) {
        result["error"] = "Mempool service not available";
        return result;
    }

    // Phase 39: Get chain database via ChainstateService (ChainManager deleted)
    auto* chain_db = chainstate ? chainstate->GetChainDB() : nullptr;
    if (!chain_db) {
        result["error"] = "Chain database not available";
        return result;
    }

    // Get mining address (REQUIRED)
    // Handle both object params {"address":"..."} and array params [{"address":"..."}]
    std::string mining_address;

    din::Json params_obj;
    if (params.isArray() && params.size() > 0) {
        params_obj = params[0];
    } else if (params.isObject()) {
        params_obj = params;
    } else {
        result["error"] = "Missing required parameter: address (e.g., {\"address\": \"din1q...\"})";
        return result;
    }

    if (!params_obj.isMember("address") || !params_obj["address"].isString()) {
        result["error"] = "Missing or invalid address parameter (e.g., {\"address\": \"din1q...\"})";
        return result;
    }

    mining_address = params_obj["address"].asString();

    if (mining_address.empty()) {
        result["error"] = "Mining address cannot be empty";
        return result;
    }

    // Basic address validation (din1... or D...)
    if (mining_address.length() < 10) {
        result["error"] = "Invalid Dinero address (too short)";
        return result;
    }

    // This changes only this candidate. The assembler regenerates fees,
    // DNRW/DNRF/DNRS, merkle and Utreexo commitments from the retained set.
    std::unordered_set<uint256> excluded_txids;
    if (params_obj.isMember("exclude_txids")) {
        const auto& requested = params_obj["exclude_txids"];
        constexpr size_t kMaxTemplateExclusions = 10000;
        if (!requested.isArray() || requested.size() > kMaxTemplateExclusions) {
            result["error"] = "exclude_txids must be an array of at most 10000 transaction IDs";
            return result;
        }
        for (const auto& entry : requested) {
            if (!entry.isString()) {
                result["error"] = "exclude_txids entries must be 64-character hexadecimal transaction IDs";
                return result;
            }
            const auto hex = entry.asString();
            if (hex.size() != 64 || hex.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
                result["error"] = "exclude_txids entries must be 64-character hexadecimal transaction IDs";
                return result;
            }
            excluded_txids.insert(uint256::FromHexUnsafe(hex));
        }
    }

    // ═══════════════════════════════════════════════════════════
    // Server-side long-polling (BIP22/BIP23 longpollid semantics)
    // ═══════════════════════════════════════════════════════════
    // If the caller passed a longpollid that matches the current tip,
    // block the RPC response until the tip advances (or the longpoll
    // timeout fires). Replaces client-side poll-every-N-seconds with
    // event-driven template refresh; latency drops from seconds to
    // the notifyBlockConnected wake interval (milliseconds).
    //
    // Timeout: 8 seconds. HTTP RPC server's client socket timeout is
    // 10s (src/daemon/http_rpc_server.h kClientSocketTimeout); we must
    // return with slack to serialize + ship before the socket closes.
    //
    // Backward-compat: absent longpollid, behavior is unchanged (return
    // current template immediately). The response always carries
    // `longpollid` set to the tip hash the template was built on, so
    // clients can opt into longpolling by echoing it back.
    if (params_obj.isMember("longpollid") && params_obj["longpollid"].isString()) {
        const std::string client_longpollid = params_obj["longpollid"].asString();
        if (!client_longpollid.empty()) {
            auto& notifier = dinero::rpc::LongPollNotifier::instance();
            notifier.waitIfCurrentTip([&] {
                const auto tip = chain_db->getTip();
                return tip.ok() && client_longpollid == tip->hash.GetHex();
            }, std::chrono::milliseconds(8000));
            // Build against fresh state below, including when a tip transition
            // happened between the generation snapshot and the database read.
            // A different current tip means the client is behind: give
            // them a fresh template immediately (no wait).
        }
    }

    // Route legacy callers before acquiring a mining owner: at the activation
    // parent that acquisition independently replays the historical prefix.
    // Unsupported callers must never start that work on every retry. Recheck
    // below under the owner as well, since the selected tip can change here.
    const auto early_tip = chain_db->getTip();
    if (early_tip.ok() && early_tip->height >= 0 && early_tip->height < INT32_MAX &&
        ::dinero::consensus::OrchardActiveForHeight(::dinero::Params(), uint32_t(early_tip->height) + 1)) {
        const auto config=std::dynamic_pointer_cast<::dinero::ConfigService>(ctx.daemon->config);
        const auto readiness=::dinero::mining::EvaluateMiningReadiness(chainstate.get(),ctx.daemon->p2p.get(),config.get());
        if(!readiness.ready) {
            InvalidateMiningJobsForSafety();PopulateTemplateSafetyError(result,readiness);return result;
        }
        bool capable = false;
        if (params_obj["capabilities"].isArray())
            for (const auto& capability : params_obj["capabilities"])
                if (capability.isString() && capability.asString() == "orchard-immutable-jobs-v1") capable = true;
        if (!capable || !excluded_txids.empty()) {
            result["error"] = "Orchard mining requires immutable job support; use mining.getjob and mining.submit";
            return result;
        }
        result["profile"] = "orchard-v1";
        result["height"] = early_tip->height + 1;
        result["previousblockhash"] = early_tip->hash.GetHex();
        result["longpollid"] = early_tip->hash.GetHex();
        result["immutable_job_rpc"] = "mining.getjob";
        return result;
    }

    // Longpoll has finished. Keep selected coins, forest and tip from changing
    // during readiness, construction and response serialization; acquire before pool use.
    auto chain_guard = ::dinero::ChainstateService::AcquireMiningReadGuard(chainstate);
    if(!chain_guard) {
        result["error"] = "Selected mining owner unavailable";
        return result;
    }

    // Safety gate: refuse templates when disconnected/behind, unless explicitly
    // configured for isolated mining (regtest default).
    auto config_service = std::dynamic_pointer_cast<::dinero::ConfigService>(ctx.daemon->config);
    const auto readiness = ::dinero::mining::EvaluateMiningReadiness(
        chainstate.get(),
        ctx.daemon->p2p.get(),
        config_service.get());
    if (!readiness.ready) {
        InvalidateMiningJobsForSafety();
        PopulateTemplateSafetyError(result, readiness);
        ::dinero::g_logger.warning("[v14 GBT] Template rejected by safety gate: reason=" +
                                   readiness.reason_code + ", detail=" + readiness.message);
        return result;
    }
    if (readiness.serving_active_tip_continuity) {
        result["mining_continuity"] = true;
        result["active_tip_hash"] = readiness.active_tip_hash;
        result["best_header_hash"] = readiness.best_header_hash;
        result["best_header_height"] = readiness.best_header_height;
        ::dinero::g_logger.warning("[v14 GBT] Header/body convergence pending; serving validated active-tip continuity job");
    }

    // A legacy GBT does not contain the mandatory typed Orchard proof frame.
    // Advertise the immutable-job contract only to upgraded clients; never
    // issue legacy work that cannot be accepted at the activation boundary.
    const auto routing_tip = chain_db->getTip();
    if (!routing_tip.ok() || routing_tip->height < 0 || routing_tip->height >= INT32_MAX) {
        result["error"] = "Selected mining parent unavailable";
        return result;
    }
    if (::dinero::consensus::OrchardActiveForHeight(::dinero::Params(), uint32_t(routing_tip->height) + 1)) {
        bool capable = false;
        if (params_obj["capabilities"].isArray())
            for (const auto& capability : params_obj["capabilities"])
                if (capability.isString() && capability.asString() == "orchard-immutable-jobs-v1") capable = true;
        if (!capable || !excluded_txids.empty()) {
            result["error"] = "Orchard mining requires immutable job support; use mining.getjob and mining.submit";
            return result;
        }
        result["profile"] = "orchard-v1";
        result["height"] = routing_tip->height + 1;
        result["previousblockhash"] = routing_tip->hash.GetHex();
        result["longpollid"] = routing_tip->hash.GetHex();
        result["immutable_job_rpc"] = "mining.getjob";
        return result;
    }

    // ========================================================================
    // v0.14.0.4: Delegate to BlockAssembler::CreateNewBlock()
    // This is the ONLY place transaction selection happens (no duplication)
    // ========================================================================

    // Acquire after longpoll; retain the pool through response serialization.
    auto pool_use = ::dinero::MempoolService::AcquirePoolUse(mempool_service);
    if (!pool_use) {
        result["error"] = "Mempool service unavailable for template construction";
        return result;
    }
    ::dinero::BlockAssembler assembler(chain_db);
    assembler.SetHeaderChainSelector(ctx.daemon->header_chain);
    assembler.setMempool(&pool_use->Pool());

    // ========================================================================
    // v0.14.0.4: Configure Utreexo forest and UTXO provider for proof generation
    // Without these, CreateNewBlock() skips utreexo computation and blocks
    // submitted by external miners will be rejected.
    // ========================================================================
    auto* utreexo_forest = chainstate->utreexoForest();

    // Phase 7: chain-scoped IUTXOProvider.
    //
    // Previously this wired WalletUTXOAdapter(utxoIndex) — a wallet-scoped
    // view that only reports UTXOs the local wallet considers "mine".
    // BlockAssembler's FilterChainBackedTemplateTransactions then deferred
    // any tx whose input prevout wasn't in that view as "non-chain-backed",
    // silently excluding legitimate spends of UTXOs other wallets own
    // (and spends of P2MR outputs until Phase 6 Commit 6 taught the wallet
    // to recognize them). The miner should see the entire chain UTXO set,
    // not just this wallet's holdings.
    //
    // ChainstateService's ConsensusUTXOSet is the single source of truth
    // for chain UTXO state (Phase 2 pure-consensus architecture) and
    // IConsensusUTXOSet extends IUTXOProvider. We alias it into a
    // non-owning shared_ptr — ChainstateService retains ownership via
    // its unique_ptr and outlives every template it hands out.
    auto* consensus_utxo_set = chainstate->GetConsensusUTXOSet();
    if (utreexo_forest && consensus_utxo_set) {
        std::shared_ptr<dinero::consensus::IUTXOProvider> utxo_adapter(
            static_cast<dinero::consensus::IUTXOProvider*>(consensus_utxo_set),
            [](dinero::consensus::IUTXOProvider*) { /* non-owning: chainstate owns the backing set */ });
        assembler.SetConsensusUTXOSet(consensus_utxo_set);  // snapshot forest under shared lock (UAF guard)
        assembler.SetUTXOProvider(utxo_adapter);
        ::dinero::g_logger.debug("[v14 GBT] Utreexo forest + chain-scoped ConsensusUTXOSet configured");
    } else {
        ::dinero::g_logger.warning("[v14 GBT] Utreexo forest or ConsensusUTXOSet unavailable - "
                                "blocks may be rejected at height 2+");
    }

    // Wire BlockValidator for Utreexo root computation (single source of truth)
    auto* block_validator = chainstate->GetBlockValidator();
    if (!block_validator) {
        result["error"] = "Block validator unavailable (Utreexo oracle not wired)";
        ::dinero::g_logger.error("[v14 GBT] BlockValidator missing; refusing template generation");
        return result;
    }
    assembler.SetBlockValidator(block_validator);

    // Create block template (CPFP-aware, deterministic, with Utreexo proof)
    std::unordered_map<uint256, uint64_t> transaction_fees;
    auto block = assembler.CreateNewBlock(mining_address, excluded_txids, &transaction_fees);

    if (!block) {
        const std::string& detail = assembler.getLastTemplateError();
        result["error"] = detail.empty() ? "Failed to create block template"
                                         : "Failed to create block template: " + detail;
        return result;
    }

    // Get block template statistics
    auto stats = assembler.getBlockTemplateStats();

    // ========================================================================
    // Convert to Dinero JSON format (with Utreexo extensions)
    // ========================================================================

    result["version"] = static_cast<int>(block->header.version);
    result["previousblockhash"] = block->header.prev_block_hash.GetHex();  // Consensus→RPC
    // longpollid: tip token for client-side server long-polling. Client
    // echoes it back in subsequent getblocktemplate calls; when it matches
    // the current tip, the server holds the response until the tip advances.
    // See the longpoll block above and include/rpc/longpoll_notifier.h.
    result["longpollid"] = block->header.prev_block_hash.GetHex();
    result["height"] = static_cast<int>(stats.height);

    // Timestamp: publish the exact header time used to compute ASERT bits.
    uint64_t current_time = ::dinero::rpc::SelectGbtTemplateTime(
        block->header.timestamp,
        static_cast<uint64_t>(std::time(nullptr)));
    result["curtime"] = static_cast<int64_t>(current_time);
    uint64_t min_time = current_time;
    auto tip_result = chain_db->getTip();
    if (tip_result.ok()) {
        auto tip_header_result = chain_db->getHeader(tip_result.value().hash);
        if (tip_header_result.ok()) {
            min_time = std::max(current_time, tip_header_result.value().timestamp + 1);
        }
    }
    result["mintime"] = static_cast<int64_t>(min_time);

    // Difficulty bits (hex format)
    std::ostringstream bits_hex;
    bits_hex << std::hex << std::setfill('0') << std::setw(8) << block->header.difficulty;
    result["bits"] = bits_hex.str();

    // ========================================================================
    // v0.14.0.4: Compute proper target from bits
    // External miners need this to validate their PoW solutions
    // ========================================================================
    std::string target = ::dinero::DineroPoW::BitsToTargetHex(block->header.difficulty);
    result["target"] = target;

    // ========================================================================
    // v0.14.0.4: Return Utreexo commitment (AFTER-state) from block header
    // This is CRITICAL for external miners - blocks without proper utreexo_root
    // will be rejected once full rules are active.
    // ========================================================================
    std::string utreexo_commitment = block->header.utreexo_root.GetHex();

    // Structured utreexo object per MINER_PROTOCOL_V1.md spec
    din::Json utreexo_obj;
    const uint32_t utreexo_activation_height = dinero::consensus::GetUtreexoActivationHeight();

    utreexo_obj["enabled"] = true;
    utreexo_obj["required"] = (stats.height >= utreexo_activation_height);
    utreexo_obj["activation_height"] = static_cast<int>(utreexo_activation_height);
    utreexo_obj["commitment"] = utreexo_commitment;
    utreexo_obj["placement"] = "block_header";
    utreexo_obj["commitment_offset"] = 68;  // 0x44 in header
    utreexo_obj["commitment_version"] = 1;
    result["utreexo"] = utreexo_obj;

    // Keep legacy field for backwards compatibility with existing miners
    result["utreexocommitment"] = utreexo_commitment;

    ::dinero::g_logger.info("[v14 GBT] Utreexo commitment: " + utreexo_commitment.substr(0, 16) + "...");
    ::dinero::g_logger.info("[v14 GBT] Target: " + target.substr(0, 16) + "...");

    // Coinbase value (subsidy + fees)
    uint64_t coinbase_value = 0;
    if (!block->vtx.empty() && block->vtx[0].IsCoinbase() && !block->vtx[0].vout.empty()) {
        coinbase_value = block->vtx[0].vout[0].value.GetUna();
    }
    result["coinbasevalue"] = static_cast<int64_t>(coinbase_value);

    // ========================================================================
    // v0.14.0.5: Return canonical coinbasetxn for Utreexo compatibility
    // The daemon owns the coinbase. External miners MUST use this exact
    // coinbase (with extranonce in witness only) to match the Utreexo
    // commitment. This is the only sane architecture for Utreexo + mining.
    // ========================================================================
    if (!block->vtx.empty() && block->vtx[0].IsCoinbase()) {
        const auto& coinbase_tx = block->vtx[0];

        // Serialize coinbase transaction (with witness for extranonce placement)
        auto coinbase_serialized = coinbase_tx.Serialize(::dinero::TxSerializationMode::WithWitness);
        std::ostringstream coinbase_hex;
        for (uint8_t byte : coinbase_serialized) {
            coinbase_hex << std::hex << std::setfill('0') << std::setw(2) << static_cast<int>(byte);
        }

        din::Json coinbasetxn;
        coinbasetxn["data"] = coinbase_hex.str();
        coinbasetxn["txid"] = coinbase_tx.GetTxid().AsUint256().GetHex();
        coinbasetxn["hash"] = coinbase_tx.GetWtxid().AsUint256().GetHex();  // wtxid for witness

        // ====================================================================
        // WITNESS NONCE METADATA (Utreexo-compatible extranonce)
        // ====================================================================
        // Tell miners exactly where to inject their extranonce in the serialized
        // coinbase. This is in the witness section, so modifying it does NOT
        // change the coinbase txid - preserving the Utreexo commitment.
        // ====================================================================
        if (stats.witness_nonce_offset > 0 && stats.witness_nonce_size == 8) {
            din::Json witness_nonce;
            witness_nonce["offset"] = static_cast<int64_t>(stats.witness_nonce_offset);
            witness_nonce["size"] = static_cast<int>(stats.witness_nonce_size);
            coinbasetxn["witness_nonce"] = witness_nonce;

            ::dinero::g_logger.debug("[v14 GBT] Witness nonce: offset=" +
                std::to_string(stats.witness_nonce_offset) + ", size=8");
        }

        result["coinbasetxn"] = coinbasetxn;

        ::dinero::g_logger.info("[v14 GBT] Canonical coinbasetxn included (txid: " +
            coinbase_tx.GetTxid().AsUint256().GetHex().substr(0, 16) + "...)");

        // Store template for submitblock coinbase-modification guard
        {
            std::lock_guard<std::mutex> lock(g_template_mutex);
            MiningTemplate tmpl;
            tmpl.utreexo_root_hex = utreexo_commitment;
            tmpl.coinbase_txid_hex = coinbase_tx.GetTxid().AsUint256().GetHex();
            tmpl.height = stats.height;
            g_recent_templates.push_back(tmpl);
            while (g_recent_templates.size() > MAX_RECENT_TEMPLATES) {
                g_recent_templates.pop_front();
            }
        }
    }

    // Transactions (exclude coinbase, include full data)
    din::Json transactions(Json::arrayValue);
    for (size_t i = 1; i < block->vtx.size(); i++) {
        const auto& tx = block->vtx[i];

        din::Json tx_obj;
        std::string txid_hex = tx.GetTxid().AsUint256().GetHex();  // Consensus→RPC: TxId to hex
        tx_obj["txid"] = txid_hex;

        // Serialize transaction to hex
        auto tx_serialized = tx.Serialize();
        std::ostringstream hex_stream;
        for (uint8_t byte : tx_serialized) {
            hex_stream << std::hex << std::setfill('0') << std::setw(2) << static_cast<int>(byte);
        }
        tx_obj["data"] = hex_stream.str();

        // This fee belongs to the same immutable selection as the returned body.
        tx_obj["fee"] = static_cast<int64_t>(transaction_fees.at(tx.GetTxid().AsUint256()));

        transactions.append(tx_obj);
    }
    result["transactions"] = transactions;

    // Block weight and size
    result["weight"] = static_cast<int64_t>(stats.block_weight);
    result["size"] = static_cast<int64_t>(stats.block_size);

    // Total fees
    result["totalfees"] = static_cast<int64_t>(stats.total_fees);

    // Capabilities
    din::Json capabilities(Json::arrayValue);
    capabilities.append("proposal");
    result["capabilities"] = capabilities;

    // Utreexo and DNRS commit to this exact transaction set. ASERT also
    // derives nBits from the template timestamp. Changing any of these fields
    // requires a fresh template, not a locally edited one.
    result["mutable"] = din::Json(Json::arrayValue);

    din::Json rules(Json::arrayValue);
    rules.append("csv");
    rules.append("segwit");
    rules.append("utreexo");
    const bool state_commitment_active = ::dinero::consensus::IsStateCommitmentActive(
        stats.height, ::dinero::Params().state_commitment_activation_height);
    if (state_commitment_active) {
        const auto commitment = ::dinero::consensus::FindStateCommitment(block->vtx.at(0));
        if (commitment.status != ::dinero::consensus::StateCommitmentStatus::Ok) {
            din::Json failure;
            failure["error"] = "Assembler returned a missing or invalid DNRS commitment";
            return failure;
        }
        rules.append("statecommitment");
        din::Json binding;
        binding["version"] = 1;
        binding["root"] = commitment.root.GetHex();
        binding["output_index"] = static_cast<int64_t>(commitment.index);
        const auto& script = block->vtx[0].vout[commitment.index].scriptPubKey;
        std::ostringstream encoded;
        for (uint8_t byte : script) {
            encoded << std::hex << std::setfill('0') << std::setw(2) << static_cast<int>(byte);
        }
        binding["script"] = encoded.str();
        result["statecommitment"] = binding;
    }
    result["rules"] = rules;

    ::dinero::g_logger.info("[v14 GBT] Block template created: height=" +
        std::to_string(stats.height) +
        ", txs=" + std::to_string(stats.total_txs) +
        ", fees=" + std::to_string(stats.total_fees) + " una" +
        ", utreexo=" + (utreexo_commitment.substr(0, 8) == "00000000" ? "ZERO" : "SET"));

    return result;
}

// ============================================================================
// v0.14.0.3: submitblock RPC
// ============================================================================

/**
 * submitblock - Submit a mined block
 *
 * Validates PoW, header fields, and transaction ordering, then hands off
 * to consensus pipeline for full validation.
 *
 * Usage:
 *   submitblock "blockhex"
 *
 * Returns:
 *   null on success, error string on failure
 */
din::Json rpc_submitblock_v14(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    // Validate parameters
    if (!params.isArray() || params.size() < 1) {
        result["error"] = "Missing block data parameter";
        return result;
    }

    if (!params[0].isString()) {
        result["error"] = "Block data must be a hex string";
        return result;
    }

    std::string block_hex = params[0].asString();

    if (block_hex.empty()) {
        result["error"] = "Block data cannot be empty";
        return result;
    }

    // Validate hex format
    if (block_hex.length() % 2 != 0) {
        result["error"] = "Invalid hex string (odd length)";
        return result;
    }

    for (char c : block_hex) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            result["error"] = "Invalid hex string (non-hex character)";
            return result;
        }
    }

    // ========================================================================
    // Delegate to BlockAcceptor for full validation and acceptance.
    //
    // A previous version of this handler also performed an early
    // "coinbase-modified-after-template" guard that rejected any block
    // whose utreexo_root was not among the recently-issued GBT templates
    // (g_recent_templates). That guard assumed the daemon owns block
    // assembly and external miners may only vary nonce/timestamp.
    //
    // Stratum V2 Job Declaration (SV2-JD) flips that assumption: the
    // miner picks its own coinbase outputs and derives a correct
    // post-block utreexo_root locally. With the guard in place, such
    // blocks were rejected even when the submitted root was consistent
    // with the coinbase and the pre-block accumulator state.
    //
    // The guard was redundant in any case: BlockAcceptor::ConnectBlock
    // calls ComputeUtreexoRootPure against the submitted block's
    // contents and rejects with `bad-utreexo-root` if the header's root
    // doesn't match what the block actually implies. That check is the
    // canonical one — it catches both "miner mutated the coinbase"
    // AND "miner computed the root wrong" cases, and it does not
    // require the daemon to have first issued a matching template.
    // ========================================================================

    auto accept_result = ::dinero::BlockAcceptor::AcceptBlockFromRPC(block_hex, "submitblock_v14");

    if (accept_result.rejected()) {
        result["error"] = accept_result.reason;
        ::dinero::g_logger.error("[v14 SBT] Block rejected: " + accept_result.reason);
        return result;
    }

    // Success - return null (BIP 22 spec)
    ::dinero::g_logger.info("[v14 SBT] Block accepted successfully");
    return din::Json(Json::nullValue);
}

// ============================================================================
// Stratum v2-style mining: immutable server-side block assembly
// ============================================================================
// The daemon owns full block construction. Miners only grind nonce/ntime.
//
// mining.getjob  → daemon builds block via CreateNewBlock(), stores the
//                  immutable Block object, returns 128-byte header + target
// mining.submit  → miner sends job_id + nonce (+ntime), daemon validates PoW
//                  via struct field access (no byte offsets), submits if valid
//
// This eliminates coinbase-modification issues entirely: the miner never
// touches the coinbase, transaction set, or utreexo proof.
// ============================================================================

// Helper: encode raw bytes as lowercase hex
static std::string to_hex(const uint8_t* data, size_t len) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(digits[data[i] >> 4]);
        out.push_back(digits[data[i] & 0x0f]);
    }
    return out;
}

static std::string to_hex(const std::string& binary) {
    return to_hex(reinterpret_cast<const uint8_t*>(binary.data()), binary.size());
}

// ---------------------------------------------------------------------------
// MiningJob: immutable server-side block template with structured fields
// ---------------------------------------------------------------------------
struct MiningJob {
    std::string job_id;
    dinero::Block block;                       // Historical body only
    std::shared_ptr<const dinero::OrchardMiningTemplate> orchard;
    std::weak_ptr<dinero::ChainstateService> orchard_owner;
    const dinero::BlockHeader& Header() const noexcept {
        return orchard ? orchard->Header() : block.header;
    }
    uint256 tip_hash_at_creation;              // block.header.prev_block_hash
    uint32_t height = 0;
    uint32_t bits = 0;
    uint64_t template_time = 0;                // Original timestamp from CreateNewBlock
    uint64_t max_time = 0;                     // template_time + 7200
    std::string target_hex;                    // Display-format target (from BitsToTargetHex)
    std::string coinbase_txid_hex;             // For guard verification
    std::string utreexo_root_hex;              // For guard verification
    std::chrono::steady_clock::time_point created_at;
};

// ---------------------------------------------------------------------------
// MiningJobStore: thread-safe, bounded, TTL-expiring job cache
// ---------------------------------------------------------------------------
class MiningJobStore {
    mutable std::mutex mutex_;
    std::map<std::string, std::shared_ptr<const MiningJob>> jobs_;
    std::map<std::string, uint64_t> last_use_;
    uint64_t access_counter_ = 0;
    uint64_t counter_ = 0;
    static constexpr size_t MAX_JOBS = 32;
    static constexpr int TTL_SECONDS = 600;  // 10 minutes

    // Must be called with mutex_ held
    void evict_expired_locked() {
        auto now = std::chrono::steady_clock::now();
        for (auto it = jobs_.begin(); it != jobs_.end(); ) {
            auto age_s = std::chrono::duration_cast<std::chrono::seconds>(
                now - it->second->created_at).count();
            if (age_s > TTL_SECONDS) {
                last_use_.erase(it->first);
                it = jobs_.erase(it);
            } else {
                ++it;
            }
        }
    }

public:
    // Store a job, return its ID. Evicts expired/oldest as needed.
    std::string store(MiningJob job) {
        std::lock_guard<std::mutex> lock(mutex_);
        evict_expired_locked();
        ++counter_;
        std::ostringstream oss;
        oss << std::hex << std::setfill('0')
            << std::setw(16) << counter_
            << std::setw(8) << job.height;
        std::string id = oss.str();
        job.job_id = id;

        while (jobs_.size() >= MAX_JOBS) {
            const auto oldest = std::min_element(last_use_.begin(), last_use_.end(),
                [](const auto& a, const auto& b) { return a.second < b.second; });
            jobs_.erase(oldest->first); last_use_.erase(oldest);
        }
        last_use_[id] = ++access_counter_;

        jobs_[id] = std::make_shared<const MiningJob>(std::move(job));
        return id;
    }

    // Look up job by ID. Returns nullptr if not found or expired.
    std::shared_ptr<const MiningJob> lookup(const std::string& job_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        evict_expired_locked();
        auto it = jobs_.find(job_id);
        if (it == jobs_.end()) return nullptr;
        last_use_[job_id] = ++access_counter_;
        return it->second;
    }

    // Remove a single job (e.g. after successful block submission).
    void remove(const std::string& job_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        jobs_.erase(job_id); last_use_.erase(job_id);
    }

    // Remove every cached job (used when mining readiness becomes unsafe).
    void invalidate_all() {
        std::lock_guard<std::mutex> lock(mutex_);
        jobs_.clear();
        last_use_.clear();
    }

    // Evict all jobs whose tip doesn't match current_tip.
    void invalidate_stale(const uint256& current_tip) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = jobs_.begin(); it != jobs_.end(); ) {
            if (!(it->second->tip_hash_at_creation == current_tip)) {
                last_use_.erase(it->first);
                it = jobs_.erase(it);
            } else {
                ++it;
            }
        }
    }
};

static MiningJobStore g_job_store;

namespace {
void InvalidateMiningJobsForSafety() {
    g_job_store.invalidate_all();
}
}  // namespace

namespace {
std::shared_ptr<const dinero::OrchardMiningTemplate> DeriveOrchardPayoutJob(
    const dinero::OrchardMiningTemplate& base, const din::Json& request,
    dinero::MiningChainstateReadGuard& guard) {
    auto coinbase = base.Transactions().front().Historical();
    uint64_t expected = 0;
    for (const auto& output : coinbase.vout) {
        const auto sum = dinero::CheckedAddUna(expected, output.value.GetUna());
        if (!sum) throw std::invalid_argument("Coinbase value overflow");
        expected = *sum;
    }
    // The selected owner regenerates every witness/filter/state commitment.
    // They are never supplied by a pool or copied from a previous coinbase ID.
    std::erase_if(coinbase.vout, [](const auto& output) {
        return !output.scriptPubKey.empty() && output.scriptPubKey.front() == 0x6a;
    });
    if (request.isMember("coinbase_outputs")) {
        const auto& outputs = request["coinbase_outputs"];
        if (!outputs.isArray() || outputs.empty() || outputs.size() > 1024)
            throw std::invalid_argument("Invalid pool payout count");
        std::vector<dinero::TxOutput> payouts;
        uint64_t sum = 0;
        for (const auto& output : outputs) {
            if (!output.isObject() || !output["value_una"].isUInt64() ||
                !output["script_pubkey_hex"].isString())
                throw std::invalid_argument("Invalid pool payout output");
            const auto script_hex = output["script_pubkey_hex"].asString();
            std::vector<uint8_t> script;
            if (script_hex.empty() || script_hex.size() > 20000 ||
                !::util::unhex(script_hex, script) || script.empty() || script.front() == 0x6a)
                throw std::invalid_argument("Invalid pool payout script");
            const auto value = output["value_una"].asUInt64();
            const auto total = dinero::CheckedAddUna(sum, value);
            if (!total || *total > expected) throw std::invalid_argument("Pool payout exceeds coinbase value");
            sum = *total;
            payouts.emplace_back(dinero::AmountUna::Una(value), script);
        }
        if (sum != expected) throw std::invalid_argument("Pool payouts must equal the exact coinbase value");
        coinbase.vout = std::move(payouts);
    }
    if (request.isMember("coinbase_extranonce")) {
        if (!request["coinbase_extranonce"].isUInt())
            throw std::invalid_argument("Invalid pool coinbase extranonce");
        const uint32_t extranonce = request["coinbase_extranonce"].asUInt();
        auto& script = coinbase.vin.front().scriptSig;
        if (script.size() > 95) throw std::invalid_argument("Coinbase script exceeds extranonce bound");
        script.push_back(4);
        for (unsigned i = 0; i < 4; ++i) script.push_back(uint8_t(extranonce >> (8 * i)));
    }
    const auto& transactions = base.Transactions();
    const auto result = guard.BuildOrchardTemplate(base.Header(), coinbase,
        std::span<const dinero::MempoolTransaction>(transactions).subspan(1), base.Height());
    if (!result || result->Height() != base.Height() ||
        result->Header().prev_block_hash != base.Header().prev_block_hash ||
        result->TotalFees() != base.TotalFees() || result->Weight() > 4000000 ||
        result->Transactions().size() != transactions.size())
        throw std::runtime_error("Derived pool job identity unavailable");
    for (size_t i = 1; i < transactions.size(); ++i)
        if (result->Transactions()[i].Serialize() != transactions[i].Serialize())
            throw std::runtime_error("Derived pool job changed selected transactions");
    return result;
}
} // namespace

// ---------------------------------------------------------------------------
// mining.getjob — build immutable block, store server-side, return header
// ---------------------------------------------------------------------------
//
// Params: [{"address": "din1..."}]
//
// Returns:
//   job_id, header_hex (256 hex chars), target, height, bits, prev_hash,
//   nonce_offset/size, ntime_offset/size (from offsetof), min_time, max_time
//
din::Json rpc_mining_getjob(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    // --- Service access (same pattern as getblocktemplate) ---
    if (!ctx.daemon) {
        result["error"] = "DaemonContext not available";
        return result;
    }
    auto chainstate = std::dynamic_pointer_cast<::dinero::ChainstateService>(ctx.daemon->chainstate);
    if (!chainstate) {
        result["error"] = "Chainstate service not available";
        return result;
    }
    auto mempool_service = std::dynamic_pointer_cast<::dinero::MempoolService>(ctx.daemon->mempool);
    if (!mempool_service) {
        result["error"] = "Mempool service not available";
        return result;
    }
    auto* chain_db = chainstate->GetChainDB();
    if (!chain_db) {
        result["error"] = "Chain database not available";
        return result;
    }

    // --- Parse mining address ---
    din::Json params_obj;
    if (params.isArray() && params.size() > 0)      params_obj = params[0];
    else if (params.isObject())                       params_obj = params;
    else { result["error"] = "Missing required parameter: address"; return result; }

    if (params_obj.isMember("include_block") && !params_obj["include_block"].isBool()) {
        result["error"] = "include_block must be a boolean";
        return result;
    }
    if (!params_obj.isMember("address") || !params_obj["address"].isString()) {
        result["error"] = "Missing or invalid address parameter";
        return result;
    }
    std::string mining_address = params_obj["address"].asString();
    if (mining_address.empty() || mining_address.length() < 10) {
        result["error"] = "Invalid mining address";
        return result;
    }

    if (params_obj["longpollid"].isString()) {
        const auto client_tip=params_obj["longpollid"].asString();
        if (!client_tip.empty())
            dinero::rpc::LongPollNotifier::instance().waitIfCurrentTip([&] {
                const auto tip=chain_db->getTip();
                return tip.ok() && client_tip==tip->hash.GetHex();
            }, std::chrono::milliseconds(8000));
    }

    auto chain_guard = ::dinero::ChainstateService::AcquireMiningReadGuard(chainstate);
    if(!chain_guard) {
        result["error"] = "Selected mining owner unavailable";
        return result;
    }

    // Apply the same safety gate as getblocktemplate to prevent local-only
    // template generation while disconnected/behind.
    auto config_service = std::dynamic_pointer_cast<::dinero::ConfigService>(ctx.daemon->config);
    const auto readiness = ::dinero::mining::EvaluateMiningReadiness(
        chainstate.get(),
        ctx.daemon->p2p.get(),
        config_service.get());
    if (!readiness.ready) {
        InvalidateMiningJobsForSafety();
        PopulateTemplateSafetyError(result, readiness);
        ::dinero::g_logger.warning("[mining.getjob] Job rejected by safety gate: reason=" +
                                   readiness.reason_code + ", detail=" + readiness.message);
        return result;
    }
    if (readiness.serving_active_tip_continuity) {
        result["mining_continuity"] = true;
        result["active_tip_hash"] = readiness.active_tip_hash;
        result["best_header_hash"] = readiness.best_header_hash;
        result["best_header_height"] = readiness.best_header_height;
    }

    // --- Build block via CreateNewBlock (single authoritative source) ---
    auto pool_use = ::dinero::MempoolService::AcquirePoolUse(mempool_service);
    if (!pool_use) {
        result["error"] = "Mempool service unavailable for job construction";
        return result;
    }
    ::dinero::BlockAssembler assembler(chain_db);
    assembler.SetHeaderChainSelector(ctx.daemon->header_chain);
    assembler.setMempool(&pool_use->Pool());

    const auto selected_tip = chain_db->getTip();
    if (!selected_tip.ok() || selected_tip->height < 0 || selected_tip->height >= INT32_MAX ||
        !::dinero::consensus::OrchardProfileConfigurationValid(::dinero::Params())) {
        result["error"] = "Selected mining parent unavailable";
        return result;
    }
    MiningJob job;
    if (::dinero::consensus::OrchardActiveForHeight(::dinero::Params(), uint32_t(selected_tip->height) + 1)) {
        try {
            if (params_obj.isMember("base_job_id")) {
                if (!params_obj["base_job_id"].isString())
                    throw std::invalid_argument("Invalid base job identity");
                const auto base = g_job_store.lookup(params_obj["base_job_id"].asString());
                if (!base || !base->orchard || base->orchard_owner.lock() != chainstate ||
                    base->tip_hash_at_creation != selected_tip->hash)
                    throw std::invalid_argument("Pool base job expired or selected parent changed");
                job.orchard = base->orchard;
            } else {
                // A block that arrives while the job is built is not an error:
                // build it once more on the new tip (rpc/orchard_job_retry.h).
                bool rebuilt = false;
                job.orchard = ::dinero::rpc::BuildOrchardJobOnceMoreIfTipMoved(
                    [&] { return assembler.CreateOrchardBlock(mining_address, *chain_guard); },
                    [&]() -> std::optional<uint256> {
                        const auto now = chain_db->getTip();
                        if (!now.ok()) return std::nullopt;
                        return now->hash;
                    },
                    selected_tip->hash, &rebuilt);
                if (rebuilt)
                    ::dinero::g_logger.info("[mining.getjob] a block arrived while the job was being built; "
                                            "the job was built again on the new tip");
            }
            if (job.orchard && (params_obj.isMember("coinbase_outputs") ||
                params_obj.isMember("coinbase_extranonce")))
                job.orchard = DeriveOrchardPayoutJob(*job.orchard, params_obj, *chain_guard);
        } catch (const std::exception& error) {
            // Keep the RPC refusal stable; retain the construction cause in
            // the node log for diagnosis without exposing it over JSON-RPC.
            try { ::dinero::g_logger.warning(std::string("[Orchard mining diagnostic] ") + error.what()); }
            catch (...) {}
            result["error"] = "Selected Orchard mining construction unavailable";
            return result;
        }
        if (!job.orchard) {
            result["error"] = "Selected Orchard mining construction unavailable";
            return result;
        }
        job.orchard_owner = chainstate;
        job.coinbase_txid_hex = job.orchard->Transactions().front().GetTxid().AsUint256().GetHex();
    } else {
        if (params_obj.isMember("base_job_id") || params_obj.isMember("coinbase_outputs") ||
            params_obj.isMember("coinbase_extranonce")) {
            result["error"] = "Pool payout jobs require the Orchard profile";
            return result;
        }
        auto* utreexo_forest = chainstate->utreexoForest();
        auto* utxo_index = chainstate->utxoIndex();
        auto* consensus_utxo_set = chainstate->GetConsensusUTXOSet();
        if (utreexo_forest && consensus_utxo_set) {
            if (!::GetConfig().utreexo_stateless) {
                // Full-node templates consume selected chain coins, including inputs
                // unrelated to the local wallet. The outer activation guard retains
                // the selected view through construction; chainstate owns the set.
                std::shared_ptr<dinero::consensus::IUTXOProvider> provider(
                    static_cast<dinero::consensus::IUTXOProvider*>(consensus_utxo_set),
                    [](dinero::consensus::IUTXOProvider*) {});
                assembler.SetConsensusUTXOSet(consensus_utxo_set);
                assembler.SetUTXOProvider(std::move(provider));
            } else if (utxo_index) {
                // Preserve the existing stateless path. Frozen/pre-base resolution
                // and the Utreexo oracle require separate qualification.
                assembler.SetConsensusUTXOSet(consensus_utxo_set);
                assembler.SetUTXOProvider(
                    std::make_shared<dinero::consensus::WalletUTXOAdapter>(utxo_index));
            }
        }

        // Wire BlockValidator for Utreexo root computation (single source of truth)
        auto* block_validator = chainstate->GetBlockValidator();
        if (!block_validator) {
            result["error"] = "Block validator unavailable (Utreexo oracle not wired)";
            ::dinero::g_logger.error("[mining.getjob] BlockValidator missing; refusing job generation");
            return result;
        }
        assembler.SetBlockValidator(block_validator);

        auto block_ptr = assembler.CreateNewBlock(mining_address);
        if (!block_ptr) {
            const std::string& detail = assembler.getLastTemplateError();
            result["error"] = detail.empty() ? "Failed to create block template"
                                             : "Failed to create block template: " + detail;
            return result;
        }

        job.block = *block_ptr;
        if (!block_ptr->vtx.empty()) job.coinbase_txid_hex = block_ptr->vtx[0].GetTxid().AsUint256().GetHex();
    }
    auto stats = assembler.getBlockTemplateStats();
    if (job.orchard) {
        stats.height = job.orchard->Height();
        stats.total_txs = job.orchard->Transactions().size();
        stats.total_fees = job.orchard->TotalFees();
        result["profile"] = "orchard-v1";
        const auto& coinbase = job.orchard->Transactions().front().Historical();
        const auto bytes = coinbase.Serialize(dinero::TxSerializationMode::WithWitness);
        result["coinbase_hex"] = to_hex(bytes.data(), bytes.size());
        if (params_obj.get("include_block", false).asBool()) {
            const auto& wire = job.orchard->WireBytes();
            result["block_hex"] = to_hex(wire.data(), wire.size());
            std::vector<dinero::TxId> level;
            for (const auto& transaction : job.orchard->Transactions()) level.push_back(transaction.GetTxid());
            result["coinbase_merkle_path"] = din::Json(Json::arrayValue);
            while (level.size() > 1) {
                const auto& sibling = level[1].AsUint256();
                result["coinbase_merkle_path"].append(to_hex(sibling.begin(), 32));
                if (level.size() % 2) level.push_back(level.back());
                std::vector<dinero::TxId> next;
                next.reserve(level.size() / 2);
                for (size_t i = 0; i < level.size(); i += 2)
                    next.emplace_back(dinero::consensus::ComputeTransactionMerkleRoot(
                        std::span<const dinero::TxId>(level).subspan(i, 2)));
                level = std::move(next);
            }
            if (level.empty() || level.front().AsUint256() != job.orchard->Header().merkle_root) {
                result = din::Json(); result["error"] = "Coinbase branch construction unavailable"; return result;
            }
        }
        uint64_t value = 0;
        for (const auto& output : coinbase.vout) {
            const auto sum = dinero::CheckedAddUna(value, output.value.GetUna());
            if (!sum) { result["error"] = "Coinbase value overflow"; return result; }
            value = *sum;
        }
        result["coinbase_value_una"] = static_cast<Json::UInt64>(value);
        result["transaction_count"] = static_cast<Json::UInt64>(stats.total_txs);
        result["total_fees_una"] = static_cast<Json::UInt64>(stats.total_fees);
    } else result["profile"] = "historical";
    const auto header = job.Header();
    job.tip_hash_at_creation = header.prev_block_hash;
    job.height = stats.height;
    job.bits = header.difficulty;
    job.template_time = header.timestamp;
    job.max_time = job.template_time + 7200;
    job.target_hex = ::dinero::DineroPoW::BitsToTargetHex(job.bits);
    job.utreexo_root_hex = header.utreexo_root.GetHex();
    job.created_at = std::chrono::steady_clock::now();

    // Save for logging (job will be moved)
    std::string log_utreexo = job.utreexo_root_hex.substr(0, 16);
    std::string log_coinbase = job.coinbase_txid_hex.substr(0, 16);

    // Evict jobs for stale tips, then store
    g_job_store.invalidate_stale(job.tip_hash_at_creation);
    std::string job_id = g_job_store.store(std::move(job));

    // --- Build response: header + metadata ---
    auto header_bytes = header.SerializeForHash();

    result["job_id"] = job_id;
    result["header_hex"] = to_hex(header_bytes.data(), header_bytes.size());
    result["target"] = ::dinero::DineroPoW::BitsToTargetHex(header.difficulty);
    result["height"] = static_cast<int>(stats.height);

    std::ostringstream bits_hex;
    bits_hex << std::hex << std::setfill('0') << std::setw(8) << header.difficulty;
    result["bits"] = bits_hex.str();
    result["prev_hash"] = header.prev_block_hash.GetHex();

    // Header field offsets from struct (no magic numbers)
    result["nonce_offset"] = static_cast<int>(offsetof(dinero::BlockHeader, nonce));
    result["nonce_size"]   = static_cast<int>(sizeof(dinero::BlockHeader::nonce));
    result["ntime_offset"] = static_cast<int>(offsetof(dinero::BlockHeader, timestamp));
    result["ntime_size"]   = static_cast<int>(sizeof(dinero::BlockHeader::timestamp));
    result["min_time"]     = static_cast<int64_t>(header.timestamp);
    result["max_time"]     = static_cast<int64_t>(header.timestamp + 7200);

    ::dinero::g_logger.info("[mining.getjob] job=" + job_id +
        " height=" + std::to_string(stats.height) +
        " utreexo=" + log_utreexo + "..." +
        " coinbase_txid=" + log_coinbase + "...");

    return result;
}

// ---------------------------------------------------------------------------
// mining.submit — validate nonce, check PoW, submit stored block
// ---------------------------------------------------------------------------
//
// Params: [{"job_id": "...", "nonce": 12345, "ntime": 1234567890}]
//
// Reject codes:
//   stale-job                        — job expired, TTL exceeded, or tip changed
//   invalid-ntime                    — ntime outside [template_time, template_time+7200]
//   high-hash                        — hash does not meet target
//   coinbase-modified-after-template — utreexo root integrity check failed
//   block-rejected                   — consensus validation failed
//   block-retained                   — valid so far and kept, but not the tip:
//                                      another block at this height is preferred
//                                      or still being prepared
//
// What mining.submit answers when the submitted block did not become the
// tip, or null when it did. Separate from the handler so that it can be
// tested without a node.
//
// A kept block is not a refusal of the work: the node stored it and it did
// not become the tip (another block at that height is preferred or is still
// being prepared). It is answered "block-retained", so that a miner or pool
// does not record valid work as invalid. The job is left as it is: the same
// solution sent again gets the same answer, and the job goes stale by itself
// when the tip moves. Nothing is announced to peers for a kept block, and
// the text promises nothing about what happens to it later.
din::Json MiningSubmitRefusal(const ::dinero::BlockAcceptResult& accepted, bool orchard_job,
        const ::dinero::uint256& hash, uint64_t height) {
    din::Json result;
    if (accepted.retained()) {
        result["code"] = "block-retained";
        result["error"] = "The block was kept but is not the tip: another block at this height is preferred or is "
                          "still being prepared. The node keeps it as a candidate. Ask for a new job.";
        return result;
    }
    if (accepted.rejected() || (orchard_job && (!accepted.connected ||
        accepted.block_hash != hash || accepted.height != height))) {
        result["code"] = "block-rejected";
        result["error"] = accepted.reason;
        return result;
    }
    return result; // null: accepted and, for an Orchard job, connected as this very block
}

din::Json rpc_mining_submit(const ExecutionContext& ctx, const din::Json& params) {
    din::Json result;

    // --- Parse parameters ---
    din::Json p;
    if (params.isArray() && params.size() > 0)      p = params[0];
    else if (params.isObject())                       p = params;
    else { result["error"] = "Missing parameters"; return result; }

    if (!p.isMember("job_id") || !p["job_id"].isString()) {
        result["error"] = "Missing required parameter: job_id";
        return result;
    }
    if (!p.isMember("nonce") || !p["nonce"].isUInt()) {
        result["error"] = "Missing required parameter: nonce (uint32)";
        return result;
    }

    const std::string job_id = p["job_id"].asString();
    const uint32_t nonce = p["nonce"].asUInt();
    const bool has_ntime = p.isMember("ntime");
    const uint64_t ntime = has_ntime ? static_cast<uint64_t>(p["ntime"].asInt64()) : 0;

    // --- 1. Reject jobs if mining readiness is no longer safe ---
    if (ctx.daemon) {
        auto chainstate = std::dynamic_pointer_cast<::dinero::ChainstateService>(ctx.daemon->chainstate);
        auto config_service = std::dynamic_pointer_cast<::dinero::ConfigService>(ctx.daemon->config);
        const auto readiness = ::dinero::mining::EvaluateMiningReadiness(
            chainstate.get(),
            ctx.daemon->p2p.get(),
            config_service.get());
        if (!readiness.ready) {
            InvalidateMiningJobsForSafety();
            PopulateTemplateSafetyError(result, readiness);
            result["code"] = "stale-job";
            result["error"] = readiness.message;
            ::dinero::g_logger.warning("[mining.submit] stale-job (readiness): " + readiness.reason_code);
            return result;
        }
    }

    // --- 2. Look up job (stale-job if missing/expired/TTL) ---
    auto job = g_job_store.lookup(job_id);
    if (!job) {
        result["code"] = "stale-job";
        result["error"] = "Job " + job_id + " not found (expired or invalidated)";
        ::dinero::g_logger.warning("[mining.submit] stale-job: " + job_id);
        return result;
    }

    std::shared_ptr<::dinero::ChainstateService> typed_owner;
    std::unique_ptr<::dinero::ChainstateService::BlockIngressUse> typed_chain_guard;
    if (job->orchard) {
        typed_owner = job->orchard_owner.lock();
        auto* actual_context = DaemonContext::instance();
        if (!typed_owner || !ctx.daemon || ctx.daemon->chainstate != typed_owner ||
            !actual_context || actual_context->chainstate != typed_owner) {
            result["code"] = "stale-job";
            result["error"] = "Orchard mining job owner unavailable";
            return result;
        }

    }

    // --- 3. Stale-job: tip changed since job creation ---
    // Orchard repeats this check under its final owner after detached proofs.
    if (ctx.daemon && !job->orchard) {
        auto cs = std::dynamic_pointer_cast<::dinero::ChainstateService>(ctx.daemon->chainstate);
        if (cs) {
            auto* cdb = cs->GetChainDB();
            if (cdb) {
                auto tip = cdb->getTip();
                if (tip.ok()) {
                    if (!(tip.value().hash == job->tip_hash_at_creation)) {
                        result["code"] = "stale-job";
                        result["error"] = "Chain tip changed since job " + job_id + " was created";
                        ::dinero::g_logger.warning("[mining.submit] stale-job (tip changed): " + job_id);
                        return result;
                    }
                }
            }
        }
    }

    // --- 4. Validate ntime range (invalid-ntime) ---
    if (has_ntime) {
        if (ntime < job->template_time || ntime > job->max_time) {
            result["code"] = "invalid-ntime";
            result["error"] = "ntime " + std::to_string(ntime) +
                " outside allowed range [" + std::to_string(job->template_time) +
                ", " + std::to_string(job->max_time) + "]";
            ::dinero::g_logger.warning("[mining.submit] invalid-ntime: " + std::to_string(ntime));
            return result;
        }
    }

    // --- 5. Build candidate header via struct field access (no byte offsets) ---
    dinero::BlockHeader header = job->Header();  // immutable family-specific owner
    header.nonce = nonce;
    if (has_ntime) {
        header.timestamp = ntime;
    }

    // --- 6. Compute hash and check PoW (high-hash) ---
    uint256 hash = header.GetHash();
    uint256 target = uint256::FromHexUnsafe(job->target_hex);
    if (target < hash) {
        result["code"] = "high-hash";
        result["error"] = "Hash " + hash.GetHex().substr(0, 16) +
            "... does not meet target " + job->target_hex.substr(0, 16) + "...";
        ::dinero::g_logger.debug("[mining.submit] high-hash for job " + job_id);
        return result;
    }

    // --- 7. Guard: utreexo root integrity (coinbase-modified-after-template) ---
    if (header.utreexo_root.GetHex() != job->utreexo_root_hex) {
        result["code"] = "coinbase-modified-after-template";
        result["error"] = "Utreexo root mismatch — block was modified after template creation";
        ::dinero::g_logger.error("[mining.submit] GUARD: coinbase-modified-after-template for job " + job_id);
        return result;
    }

    // --- 8. Build full block with solved header, serialize, submit ---
    std::string block_hex;
    if (job->orchard) {
        auto bytes = job->orchard->WireBytes();
        const auto prefix = header.SerializeForHash();
        if (bytes.size() < prefix.size()) {
            result["code"] = "block-rejected";
            result["error"] = "Stored Orchard mining frame unavailable";
            return result;
        }
        std::copy(prefix.begin(), prefix.end(), bytes.begin());
        block_hex = to_hex(bytes.data(), bytes.size());
    } else {
        dinero::Block candidate = job->block;
        candidate.header = header;
        block_hex = to_hex(candidate.Serialize());
    }

    if(job->orchard) {
        // Construct the immutable solved frame before acquiring the final
        // selected owner. That owner captures and verifies proofs detached,
        // then holds the selected parent through acceptance and job removal.
        typed_chain_guard = ::dinero::ChainstateService::AcquireBlockIngressUse(typed_owner,&block_hex);
        auto* final_context = DaemonContext::instance();
        if(!typed_chain_guard || !ctx.daemon || ctx.daemon->chainstate!=typed_owner ||
            !final_context || final_context->chainstate!=typed_owner) {
            result["code"] = "stale-job";
            result["error"] = "Orchard mining job owner unavailable";
            return result;
        }
        // Detached work may outlive expiry, invalidation or another successful
        // submission. Recheck the same immutable job under the final owner.
        if(g_job_store.lookup(job_id)!=job) {
            result["code"]="stale-job";
            result["error"]="Orchard mining job expired or invalidated during verification";
            return result;
        }
        const auto parent = typed_owner->GetChainDB() ? typed_owner->GetChainDB()->getTip()
            : dinero::StatusOr<dinero::TipInfo>(dinero::Status::NotFound);
        const auto* active = typed_owner->GetActiveTip();
        if (!parent.ok() || !active || active->hash != job->tip_hash_at_creation ||
            parent->hash != active->hash || parent->height != int32_t(active->height) ||
            uint64_t(active->height) + 1 != job->height) {
            result["code"] = "stale-job";
            result["error"] = "Orchard mining parent changed";
            return result;
        }
    }

    ::dinero::g_logger.info("[mining.submit] Submitting job=" + job_id +
        " nonce=" + std::to_string(nonce) +
        (has_ntime ? " ntime=" + std::to_string(ntime) : "") +
        " height=" + std::to_string(job->height) +
        " hash=" + hash.GetHex().substr(0, 16) + "...");

    auto accept_result = ::dinero::BlockAcceptor::AcceptBlockFromRPC(block_hex, "mining_submit");

    if (const auto refusal = MiningSubmitRefusal(accept_result, bool(job->orchard), hash, job->height); !refusal.isNull()) {
        result = refusal;
        if (accept_result.retained())
            ::dinero::g_logger.warning("[mining.submit] KEPT, NOT TIP: " + accept_result.reason);
        else
            ::dinero::g_logger.error("[mining.submit] REJECTED: " + accept_result.reason);
        return result;
    }

    // Keep the parent owner through canonical acceptance and job consumption.
    // BlockAcceptor's nested unlock cannot release this outer mining guard.
    g_job_store.remove(job_id);
    if (job->orchard) {
        typed_chain_guard.reset();
        accept_result.relayed=::dinero::AnnounceAcceptedOrchardBlock(typed_owner,accept_result);
    }

    ::dinero::g_logger.info("[mining.submit] ACCEPTED height=" +
        std::to_string(job->height) + " job=" + job_id +
        " hash=" + hash.GetHex());
    return din::Json(Json::nullValue);
}

// ============================================================================
// Registration
// ============================================================================

void registerMiningRPCv14() {
    extern RpcRegistry g_rpcRegistry;

    // getblocktemplate - overwrite Phase 26 implementation
    RpcMethodMeta gbt_meta;
    gbt_meta.name = "getblocktemplate";
    gbt_meta.description = "Returns a block template for mining (v0.14.0.4 - with Utreexo)";
    gbt_meta.result.type = "object";
    gbt_meta.result.desc = "Dinero block template with Utreexo commitment";

    g_rpcRegistry.registerHandler("getblocktemplate", rpc_getblocktemplate_v14, gbt_meta,
                                  RegisterMode::Overwrite, "mining_v14");

    // Also register with mining. prefix for compatibility with external miners
    g_rpcRegistry.registerHandler("mining.getblocktemplate", rpc_getblocktemplate_v14, gbt_meta,
                                  RegisterMode::Overwrite, "mining_v14");

    // submitblock - overwrite Phase 26 implementation
    RpcMethodMeta sbt_meta;
    sbt_meta.name = "submitblock";
    sbt_meta.description = "Submit a mined block (v0.14.0.4)";
    sbt_meta.result.type = "null";
    sbt_meta.result.desc = "null on success, error string on failure";

    g_rpcRegistry.registerHandler("submitblock", rpc_submitblock_v14, sbt_meta,
                                  RegisterMode::Overwrite, "mining_v14");

    // mining.getjob - Stratum-style server-side block assembly
    RpcMethodMeta job_meta;
    job_meta.name = "getjob";
    job_meta.description = "Get immutable mining job — server owns block assembly (Stratum-style)";
    job_meta.result.type = "object";
    job_meta.result.desc = "Job with header_hex, target, job_id (miners only vary nonce/ntime)";

    g_rpcRegistry.registerHandler("mining.getjob", rpc_mining_getjob, job_meta,
                                  RegisterMode::Overwrite, "mining_v14");

    // mining.submit - Submit nonce solution for a stored job
    RpcMethodMeta submit_meta;
    submit_meta.name = "submit";
    submit_meta.description = "Submit mining solution — job_id + nonce (+ntime)";
    submit_meta.result.type = "null";
    submit_meta.result.desc = "null on success, error object on failure";

    g_rpcRegistry.registerHandler("mining.submit", rpc_mining_submit, submit_meta,
                                  RegisterMode::Overwrite, "mining_v14");

    ::dinero::g_logger.info("Registered mining RPC: getblocktemplate, submitblock, mining.getjob, mining.submit");
}
