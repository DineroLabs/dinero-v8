#include "daemon/services/retained_replay_policy.h"
#include "rpc/orchard_job_retry.h"
#include "daemon/services/runtime_replay_retry.h"
#include "dinero/core/common/AddressCodec.h"
#include "consensus/pow.hpp"
#include "consensus/pow.h"
#include "consensus/pow_context.h"
#include "consensus/header_store.h"
#include "consensus/utreexo_delta_codec.h"
#include <deque>
#include "daemon/orchard_chainstate_write.h"
#include "storage/orchard_catalog_state.h"
#include "rpc/methods_vault.h"
#include "vault/vault_service.h"
#include "address/addr_codec.h"
#include "external/bech32/bech32.hpp"
#include "vault/vault_runtime.h"
#include "vault/reorg_watcher.h"
#include "vault/ledger.h"
#include "daemon/tx_relay_manager.h"
#include "daemon/utreexo_tx_payload.h"
#include "daemon/utreexo_tx_reader.h"
#include "rpc/rpc_registry.h"
#include "util/hex.h"
void registerBlockchainMethodsContext();
namespace dinero { inline void registerBlockchainMethodsContextForTest() { ::registerBlockchainMethodsContext(); } }
#ifdef DINERO_TEST_EMBEDDED_MINING
#include "solo_miner/miner.h"
#include "mining/miner.h"
#include "daemon/http_rpc_server.h"
#include "daemon/rpc_auth.h"
#endif
din::Json rpc_context_getblockchaininfo(const ExecutionContext&, const din::Json&);
din::Json rpc_context_getblockhash(const ExecutionContext&, const din::Json&);
din::Json rpc_getblocktemplate_v14(const ExecutionContext&, const din::Json&);
din::Json rpc_mining_getjob(const ExecutionContext&, const din::Json&);
din::Json rpc_mining_submit(const ExecutionContext&, const din::Json&);
#include "rpc/methods_mining_extras.h"
namespace dinero::rpc {
din::Json handle_generatetoaddress(std::shared_ptr<MiningState>, dinero::ChainDB*, const MiningExtrasConfig&, const din::Json&);
}
din::Json MiningSubmitRefusal(const ::dinero::BlockAcceptResult&, bool orchard_job, const ::dinero::uint256& hash, uint64_t height);
din::Json rpc_context_getblock(const ExecutionContext&, const din::Json&);
din::Json rpc_context_getblockheader(const ExecutionContext&, const din::Json&);
din::Json rpc_context_wallet_getrawtransaction(const ExecutionContext&, const din::Json&);
din::Json rpc_context_wallet_decoderawtransaction(const ExecutionContext&, const din::Json&);
#include "daemon/block_acceptor.h"
#include "daemon/services/logger_service.h"
#include "consensus/filter_commitment.h"
// ============================================================================
// AssumeUTXO Replay Engine unit tests (plan Task 6)
// ============================================================================
//
// Drives the REAL consensus stack: BlockValidator::ConnectBlock (full
// validation, verify_root=true) over a fresh ConsensusUTXOSet, with a
// deterministic synthetic coinbase-only chain.
//
// Chain builder provenance (plan Step 1 findings): the Phase 2.1
// Deterministic Consensus Fuzzer (tests/consensus/consensus_fuzzer.cpp)
// builds blocks but connects them via ConsensusUTXOSet::ApplyBlock — it
// leaves header.utreexo_root null, so its blocks FAIL ConnectBlock's
// consensus-critical root check ("bad-utreexo-root"), and it has no
// reusable header (inline class in a main()-bearing binary). Its coinbase
// construction is lifted here, completed with the real mining-path step:
// BlockValidator::ComputeUtreexoRootPure fills header.utreexo_root, after
// which the block passes FULL ConnectBlock validation (coinbase subsidy
// rule, 128-byte header rule, witness-commitment rules, utreexo root
// commitment). ConnectBlock does not check PoW/merkle/prev-hash linkage —
// the replay owner now runs header acceptance and identity checks itself.
//
// Genesis handling (mirrors fuzzer AND production ConnectTip): genesis
// (height 0) is NOT UTXO-neutral — genesis coinbase outputs ARE persisted in
// ChainDB (genesis_init.cpp) and carried into the live ConsensusUTXOSet via
// BulkLoad, so ExportSnapshot includes them. SeedGenesis mirrors that seeding:
// every genesis coinbase output is inserted as a coin at height 0 / coinbase=true,
// INCLUDING OP_RETURN outputs that normal ConnectBlock would skip. This was
// discovered during Task 8 e2e regression (regtest genesis carries a 100-DIN
// OP_RETURN record at height 0 that caused every honest snapshot to mismatch
// before the fix). The deterministic chain here starts at height 1 over a
// fresh set seeded via SeedGenesis; chain[i] is the block at height i+1.
//
// SHIELDED COVERAGE: this chain is transparent-only (building consensus-valid
// shielded bundles in a unit test is heavyweight). The engine's genesis-fresh
// shielded state (CommitmentTree/NullifierSet/AnchorHistory wired via
// setShieldedState) is exercised end-to-end by the Task 8 regtest integration
// test, which replays real shielded blocks through the engine.
// ============================================================================

#include <gtest/gtest.h>
#include "daemon/services/chainstate_service.h"
#ifdef DINERO_TEST_ORCHARD_ORIGIN
#include "daemon/services/orchard_parent_replay.h"
#endif
#include "daemon/services/prepared_orchard_parent.h"
#include "wallet/taproot_keys.h"
#include "wallet/taproot_tx_signer.h"
#include "consensus/shielded/bundle_builder.h"
#include "consensus/shielded/pedersen_commit.h"
#include "consensus/shielded/shielded_circuit.h"
#include "consensus/shielded/shielded_serialization.h"
#include "consensus/shielded/shielded_block_section.h"

#include "daemon/services/mempool_service.h"
#include "daemon/services/config_service.h"
#include "mining/block_assembler.h"
#include "daemon/mining_safety_gates.h"
#include "daemon/services/mining_service.h"
#include "daemon/daemon_context.h"
#include "common/ilogger.h"
#include "storage/chain_db.h"
#include "storage/block_storage.h"
#include "wallet/wallet_manager.h"
#ifdef DINERO_TEST_ORCHARD_ORIGIN
#include "wallet/runtime_origin_projection.h"
#include "wallet/runtime_index_delivery.h"
#include "wallet/runtime_wallet_recovery.h"
#include "wallet/orchard_account_delivery.h"
#include "wallet/orchard_held_coins.h"
#endif
#include <sqlite3.h>
#include <filesystem>
#include <future>
#ifdef _WIN32
#include <process.h>
#include <cstring>
#include <random>
// POSIX mkdtemp for the *_checks.h fixture headers below: MSVC has no
// equivalent. Same contract: replaces the trailing XXXXXX, creates the
// directory, returns the template or nullptr. create_directory fails on
// an existing name, preserving the no-reuse guarantee.
static char* mkdtemp(char* tmpl) {
    const size_t len = std::strlen(tmpl);
    if (len < 6 || std::strcmp(tmpl + len - 6, "XXXXXX") != 0) return nullptr;
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::random_device rd;
    for (int attempt = 0; attempt < 100; ++attempt) {
        for (size_t i = len - 6; i < len; ++i) tmpl[i] = alphabet[rd() % 36];
        std::error_code ec;
        if (std::filesystem::create_directory(tmpl, ec)) return tmpl;
    }
    return nullptr;
}
#else
#include <unistd.h>
#endif

#include <string>
#include <vector>

#include "daemon/services/assumeutxo_replay.h"
#include "daemon/config.h"
#include "consensus/chainwork.h"
#include "util/hex.h"
#include "storage/shielded_cf_comparator.h"
#include "../storage/shielded_store_fixture.h"
#undef CHECK
#ifdef DINERO_TEST_ORCHARD_ORIGIN
#include "orchard_wallet.h"
#include <secp256k1.h>
#include <secp256k1_extrakeys.h>
#include <secp256k1_schnorrsig.h>
#include "consensus/orchard_block_coins.h"
#include "consensus/script_verify.h"
#include "consensus/orchard_block_filter.h"
#include "consensus/orchard_forest_transition.h"
#include "consensus/orchard_header.h"
#include "consensus/orchard_state_root.h"
#include "consensus/witness_commitment.h"
#include "consensus/state_commitment.h"
#include "consensus/block_lifecycle.h"
#include "consensus/utreexo_maturity_leaf_activation.h"
#include "daemon/runtime_block_reader.h"
#include "storage/block_storage.h"
#endif
#include "consensus/utxo_set_digest.h"
#include "consensus/block_validation.h"
#include "consensus/chainparams.h"
#include "consensus/consensus_utxo_set.h"
#include "consensus/subsidy.h"
#include "consensus/genesis_canonical.h"
#include "consensus/merkle_root.h"
#include "primitives/block.h"
#include "primitives/transaction.h"

din::Json rpc_context_wallet_unlock(const ExecutionContext&, const din::Json&);

namespace dinero {

static int TestProcessId() {
#ifdef _WIN32
    return _getpid();
#else
    return getpid();
#endif
}

#ifdef DINERO_TEST_ORCHARD_ORIGIN
struct RuntimeV3ReadTestAccess {
    static sqlite3* Connection(UTXOIndex& index) { return index.db_; }
};
struct RuntimeOriginProjectionTestAccess {
    static auto Capture(WalletManager& wallet,uint64_t session) {return RuntimeOrdinaryDelivery::CaptureOriginDomain(wallet,session);}
    static auto CaptureBudget(WalletManager& wallet,uint64_t session,size_t bytes) {
        return RuntimeOrdinaryDelivery::CaptureOriginDomain(wallet,session,nullptr,false,bytes);
    }
    static void Check(WalletManager& wallet,const RuntimeWalletOriginProjection& p) {RuntimeOrdinaryDelivery::CheckOriginDomain(wallet,p);}
    static auto Create(const std::vector<uint8_t>& script) {
        auto p=std::unique_ptr<RuntimeWalletOriginProjection>(new RuntimeWalletOriginProjection());
        p->scripts_[script]="fixture";return p;
    }
    static void Append(RuntimeWalletOriginProjection& p,const Block& b,uint32_t height) {p.AppendValidated(b,height);}
    static void SetMaterialBudget(RuntimeWalletOriginProjection& p,size_t bytes) {p.material_limit_bytes_=bytes;}
    static void SetRetainedCharge(RuntimeWalletOriginProjection& p,size_t bytes) {p.retained_bytes_=bytes;}
    static auto PrepareCoverage(WalletManager& wallet,const RuntimeWalletCoverageProjection& source){
        return RuntimeOrdinaryDelivery::PrepareCoverage(wallet,source);
    }
    static void WriteCoverage(WalletManager& wallet,UTXOIndex& index,const RuntimeWalletCoverageProjection& source,
            const wallet::OrchardCatalogCapture& prepared,const std::function<void()>& fence){
        RuntimeOrdinaryDelivery::ReconcileCoverage(wallet,index,source,prepared,fence);
    }
    static auto ReadBalance(WalletManager& wallet,UTXOIndex& index,const RuntimeWalletCoverageProjection& source,
            const wallet::OrchardCatalogCapture& prepared,const std::string& name,const std::function<void()>& fence){
        return RuntimeOrdinaryDelivery::ReadCoverageBalance(wallet,index,source,prepared,name,fence);
    }
    static auto Advance(WalletManager& wallet,UTXOIndex& index,const RuntimeWalletCoverageProjection& source,
            const wallet::OrchardCatalogCapture& prepared,const std::function<void()>& fence){
        return RuntimeOrdinaryDelivery::AdvanceCoverage(wallet,index,source,prepared,fence);
    }
    static auto Existing(WalletManager& wallet,UTXOIndex& index,uint64_t session){
        return RuntimeOrdinaryDelivery::ExistingCoverage(wallet,index,session);
    }
};
#endif

struct ShieldedStateStartupTestAccess {
    static void SetRetainedSnapshotBaseForPayment(ChainstateService& service, uint32_t height) {
        service.promoted_base_height_ = height;
    }
    static uint64_t PoolProofChecks(ChainstateService& service) {
        std::lock_guard<AnnotatedRecursiveMutex> lock(service.activation_mutex_);
        return service.orchard_pool_proof_checks_;
    }
    static bool HasBoundaryCache(ChainstateService& service) {
        std::lock_guard lock(service.boundary_parent_cache_mutex_);
        return bool(service.boundary_parent_cache_);
    }
    static auto LockBoundaryPreparation(ChainstateService& service) {
        return std::unique_lock(service.boundary_parent_cache_mutex_);
    }
    static const auto* ActivationParentRecord(const auto& plan) {
        return plan->parent?&plan->parent->Record():nullptr;
    }
    static bool RestoreSnapshotCache(ChainstateService& service, std::string& error) {
        return service.RestoreStatefulSnapshotCoinCache(error);
    }
    static void CacheSnapshotBase(ChainstateService& service, const uint256& hash,
                                  uint32_t height, bool promoted = false) {
        service.assumeutxo_active_ = !promoted;
        service.assumeutxo_base_block_ = promoted ? uint256{} : hash;
        service.assumeutxo_base_height_ = promoted ? 0 : height;
        service.promoted_base_height_ = promoted ? height : 0;
    }
    static auto SnapshotBootstrapConfig(ChainstateService& service) {
        if(!service.config_)service.config_=std::make_shared<ConfigService>();
        return service.config_;
    }
    static void SetPromotionBase(ChainstateService& service, uint32_t height,
                                 const uint256& hash) {
        service.assumeutxo_base_height_ = height;
        service.assumeutxo_base_block_ = hash;
    }
    static bool Promote(ChainstateService& service,
                        const assumeutxo::AssumeUtxoReplayEngine& replay,
                        const std::vector<uint256>& hashes, std::string& error) {
        return service.PromoteValidatedHistory(replay, hashes, error);
    }
    static bool ActivationRetryReady(ChainstateService& service,const uint256& hash) {
        std::lock_guard<AnnotatedRecursiveMutex> lock(service.activation_mutex_);
        return service.activation_retries_.IsReady(hash,std::chrono::steady_clock::now());
    }
    static bool WaitForActivationRetry(ChainstateService& service,const uint256& hash) {
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
        while(!ActivationRetryReady(service,hash)) {
            if(std::chrono::steady_clock::now()>=deadline)return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }
    static auto CaptureActivationPlan(ChainstateService& service) {
        std::unique_ptr<ChainstateService::ActivationParentPlan> plan;
        service.ActivateBestChainPass(nullptr,plan,true);
        if(!plan || (!plan->parent && !plan->extension)) throw std::runtime_error("actual activation plan unavailable");
        return plan;
    }
    static bool CompleteActivationPlan(ChainstateService& service,const auto& plan) {
        return service.CompleteActivationParentPlan(*plan);
    }
    static void ApplyActivationPlan(ChainstateService& service,const auto& plan) {
        std::unique_ptr<ChainstateService::ActivationParentPlan> unused;
        service.ActivateBestChainPass(plan.get(),unused,false);
        if(unused) throw std::runtime_error("prepared pass requested another capture");
    }
    static auto OperatorGeneration(ChainstateService& service) {
        std::lock_guard<AnnotatedRecursiveMutex> lock(service.activation_mutex_);
        return service.ReadBlockStatusGeneration();
    }
    static auto ParentRetryAfter(ChainstateService& service) {
        std::lock_guard<AnnotatedRecursiveMutex> lock(service.activation_mutex_);
        return service.activation_parent_retry_after_;
    }
    static auto ParentRetryCandidate(ChainstateService& service) {
        std::lock_guard<AnnotatedRecursiveMutex> lock(service.activation_mutex_);
        return service.activation_parent_retry_candidate_;
    }
    static auto HoldActivationPreparation(ChainstateService& service) {
        return std::unique_lock<std::mutex>(service.activation_prepare_mutex_);
    }
    static void PumpParentRetryAt(ChainstateService& service,std::chrono::steady_clock::time_point now) {
        service.PumpActivationParentRetry(now);
    }
    static void InitializeRawIngressLogger(ChainstateService& service) {
        service.logger_ = std::make_shared<LoggerService>("");
    }
    static bool VaultSelectedHeld(ChainstateService& source) {return source.activation_mutex_.HeldByCurrentThread();}
#ifdef DINERO_TEST_ORCHARD_ORIGIN
    // Populate the real Init-created owner without replacing the index or the
    // consensus object referenced by its validator. No lifetime gate is faked.
    static void PopulateInitializedParent(ChainstateService& service,CBlockIndex& tip,
            const assumeutxo::AssumeUtxoReplayEngine& replay) {
        if (!service.utxo_index_ || !service.consensus_utxo_set_ || !service.block_validator_)
            throw std::runtime_error("actual initialized chainstate required");
        service.active_tip_=&tip;
        if (service.consensus_utxo_set_->GetSetSize()!=replay.ProvenUtxos().size())
            throw std::runtime_error("fixture initialized parent inventory");
        for (const auto& [point,coin]:replay.ProvenUtxos()) {
            const auto* loaded=service.consensus_utxo_set_->GetCoin(point);
            if (!loaded || loaded->value!=coin.value || loaded->scriptPubKey!=coin.scriptPubKey ||
                loaded->height!=coin.height || loaded->isCoinbase!=coin.isCoinbase ||
                loaded->is_confidential!=coin.is_confidential || loaded->commitment!=coin.commitment)
                throw std::runtime_error("fixture initialized parent coin mismatch");
        }
        service.consensus_utxo_set_->ReplaceForestGuarded(*replay.Forest());
        service.consensus_utxo_set_->SetBestBlock(tip.hash,tip.height);
        service.shielded_tree_=*replay.ShieldedTree();
        service.shielded_anchor_history_=*replay.ShieldedAnchors();
        if (!service.shielded_nullifiers_.DeserializeContent(replay.ShieldedNullifiers()->SerializeContent()))
            throw std::runtime_error("fixture proven parent nullifiers");
    }
    // Init-only fixtures bypass Start's publication. Publish the already
    // populated/validated parent via the production setter, not a fake sync bit.
    static void PublishEnrollmentParent(ChainstateService& service,CBlockIndex& tip) {
        auto selected=service.AcquireBlockIngressActivationLock();
        service.PublishActiveTipLocked(&tip,ChainstateService::TipPublishReason::kStartupLoad);
    }
    // RPC refusal fixture only: substitute an already-verified v3 metadata
    // handle while no WalletIndexUse exists, then restore the original handle
    // before the initialized chainstate and wallet fixtures are destroyed.
    static std::unique_ptr<UTXOIndex> SwapWalletIndexForRpc(
            ChainstateService& service,std::unique_ptr<UTXOIndex> replacement) {
        std::lock_guard<std::mutex> lock(service.wallet_index_use_mutex_);
        if(service.wallet_index_uses_ || !replacement || !service.utxo_index_)
            throw std::runtime_error("RPC index fixture requires idle initialized owner");
        auto previous=std::move(service.utxo_index_);
        service.utxo_index_=std::move(replacement);
        return previous;
    }
    static StatusOr<std::shared_ptr<const RuntimeOutboxPage>> ReadDeliveryPrefix(
            ChainstateService& service,const RuntimeOutboxCursor& captured_head) {
        return service.getRuntimeDeliveryPageAtPrefix(captured_head,captured_head,1,16*1024*1024);
    }
#endif
    static void Select(ChainstateService& service, CBlockIndex& tip) {
        service.active_tip_ = &tip;
        service.consensus_utxo_set_ = std::make_unique<consensus::ConsensusUTXOSet>();
        service.consensus_utxo_set_->SetBestBlock(tip.hash,tip.height);
    }
    // Selected-parent history fixture only; no runtime mutation API.
    static auto Boundary(ChainstateService& service) {
        std::lock_guard<AnnotatedRecursiveMutex> lock(service.activation_mutex_);
        return service.DeriveOrchardBoundaryFromSelectedHistoryUnderLock();
    }
    static void BoundaryState(ChainstateService& service, CBlockIndex& tip,
        const assumeutxo::AssumeUtxoReplayEngine& replay) {
        Select(service,tip);
        for (const auto& [point,coin]:replay.ProvenUtxos())
            if (!service.consensus_utxo_set_->AddCoin(point,coin)) throw std::runtime_error("fixture live coin");
        service.consensus_utxo_set_->ReplaceForestGuarded(*replay.Forest());
        service.shielded_tree_=*replay.ShieldedTree();
        service.shielded_anchor_history_=*replay.ShieldedAnchors();
        if (service.shielded_nullifiers_.Open(":memory:")!=consensus::shielded::NullifierSet::OpenResult::Ok ||
            !service.shielded_nullifiers_.DeserializeContent(replay.ShieldedNullifiers()->SerializeContent()))
            throw std::runtime_error("fixture nullifier state");
    }
    static void RemoveBoundaryCoin(ChainstateService& s,const OutPoint& point) {
        s.consensus_utxo_set_->SpendCoin(point);
    }
    static void InstallHistoricalMiningValidator(ChainstateService& service) {
        service.block_validator_=std::make_unique<consensus::BlockValidator>(service.consensus_utxo_set_.get());
        service.block_validator_->setShieldedState(&service.shielded_tree_,&service.shielded_nullifiers_,
            &service.shielded_anchor_history_);
        service.block_validator_->setValidationMode(consensus::ValidationMode::STATEFUL);
    }
    // First boundary fixture invokes the actual service entry points.
    static bool ConnectBoundary(ChainstateService& s,CBlockIndex* next,std::string& error,bool& invalid) {
        // Use the same independently completed parent and selected-lock owner
        // as real block ingress, rather than a raw fixture root installation.
        auto use=ChainstateService::AcquireBlockIngressUse(s.weak_from_this().lock());
        return s.ConnectTip(next,&error,&invalid);
    }
    static bool DisconnectBoundary(ChainstateService& s,CBlockIndex* next) {return s.DisconnectTip(next);}
    // Swap the live forest for another one, returning the one that was there.
    static consensus::UtreexoForest ReplaceForest(ChainstateService& s,const consensus::UtreexoForest& forest) {
        auto lock=s.AcquireBlockIngressActivationLock();
        consensus::UtreexoForest previous=s.consensus_utxo_set_->GetForest();
        s.consensus_utxo_set_->ReplaceForestGuarded(forest);
        return previous;
    }
    // "matches", "mismatch" or "unavailable" (the type itself is private).
    static std::string TipForestBeforeReorg(ChainstateService& s) {
        auto lock=s.AcquireBlockIngressActivationLock();
        switch(s.CheckTipForestBeforeReorgUnderLock()) {
            case ChainstateService::TipForestCheck::Matches: return "matches";
            case ChainstateService::TipForestCheck::Mismatch: return "mismatch";
            case ChainstateService::TipForestCheck::Unavailable: return "unavailable";
        }
        return "?";
    }
    static void MarkBodyUnreadable(ChainstateService& s,const uint256& hash) {s.unreadable_blocks_.mark(hash);}
    static bool BodyMarkedUnreadable(ChainstateService& s,const uint256& hash) {return s.unreadable_blocks_.contains(hash);}
    static bool BoundaryTipIs(const ChainstateService& s,const CBlockIndex* tip) {return s.active_tip_==tip;}
    static bool AuditBoundary(ChainstateService& s) {return s.VerifyConsensusJournalAtActiveTip();}
    static auto& CatalogWriterMutex(ChainstateService& s){return s.activation_mutex_;}
    static auto& CatalogWriterCoins(ChainstateService& s){return *s.consensus_utxo_set_;}
    static bool TryChain(ChainstateService& service) {
        if (!service.activation_mutex_.try_lock()) return false;
        service.activation_mutex_.unlock(); return true;
    }
};

namespace {

Block SelectedGenesis() {
    Block block;
    block.header = BuildCanonicalGenesis(Params()).header;
    Transaction coinbase;
    if (!TransactionSerializer::Deserialize(coinbase, Params().genesis.genesisCoinbaseHex))
        throw std::runtime_error("fixture genesis decode failed");
    block.vtx.push_back(std::move(coinbase));
    return block;
}

void SeedDirect(consensus::ConsensusUTXOSet& set) {
    const auto genesis = SelectedGenesis();
    const auto& tx = genesis.vtx.front();
    for (uint32_t i = 0; i < tx.vout.size(); ++i) {
        const auto& output = tx.vout[i];
        ASSERT_TRUE(set.AddCoin(OutPoint(tx.GetTxid(), i), consensus::UTXOEntry(
            output.value, output.scriptPubKey, 0, true, output.is_confidential, output.commitment)));
    }
}

// Real coinbase, fuzzer-style (BIP34 height in scriptSig), paying exactly
// the consensus subsidy to a deterministic height-keyed script.
Transaction MakeCoinbase(uint32_t height) {
    Transaction tx;
    tx.version = 2;
    tx.lockTime = 0;
    tx.witness_version = 0;

    TxInput in;
    in.prevout.txid = TxId();  // null txid
    in.prevout.vout = 0xffffffff;
    in.sequence = 0xffffffff;
    in.scriptSig = {static_cast<uint8_t>(height & 0xff),
                    static_cast<uint8_t>((height >> 8) & 0xff),
                    static_cast<uint8_t>((height >> 16) & 0xff),
                    static_cast<uint8_t>((height >> 24) & 0xff)};
    tx.vin.push_back(in);

    TxOutput out;
    out.value = ConsensusSubsidy::GetBlockSubsidy(height);
    std::vector<uint8_t> script(22, 0x00);  // P2WPKH shape: OP_0 PUSH20 <h>
    script[1] = 0x14;
    script[2] = static_cast<uint8_t>(height & 0xff);
    script[3] = static_cast<uint8_t>((height >> 8) & 0xff);
    out.scriptPubKey = script;
    tx.vout.push_back(out);

    return tx;
}

// Deterministic coinbase-only chain, consensus-valid from height 1.
// Mining path per block: ComputeUtreexoRootPure -> header.utreexo_root,
// then full ConnectBlock on the builder's own set to advance state.
// Returns fewer than n blocks only on builder-side validation failure.
std::vector<Block> BuildDeterministicChain(uint32_t n, uint8_t recovery_witness_version = 0) {
    std::vector<Block> chain;
    consensus::ConsensusUTXOSet set;
    consensus::BlockValidator validator(&set);

    SeedDirect(set);
    uint256 prev_hash = SelectedGenesis().GetHash();
    for (uint32_t h = 1; h <= n; ++h) {
        Block b;
        b.header.version = 1;
        b.header.prev_block_hash = prev_hash;
        b.header.timestamp = SelectedGenesis().header.timestamp + h * 120;  // fixed past base
        b.header.difficulty = 0x1d00ffff;
        b.header.nonce = 0;
        b.header.ZeroReserved();
        b.vtx.push_back(MakeCoinbase(h));
        // Exercise modern receipt scripts after the retained snapshot boundary.
        if (h == 110 && recovery_witness_version) {
            auto& script = b.vtx[0].vout[0].scriptPubKey;
            script.assign(34, uint8_t(0x25));
            script[0] = uint8_t(0x50 + recovery_witness_version); script[1] = 0x20;
        }
        b.header.merkle_root = b.vtx[0].GetTxid().AsUint256();

        uint256 root;
        std::string err;
        if (!validator.ComputeUtreexoRootPure(b, h, root, err)) {
            ADD_FAILURE() << "ComputeUtreexoRootPure failed at height " << h
                          << ": " << err;
            break;
        }
        b.header.utreexo_root = root;

        consensus::BlockUndo undo;
        if (!validator.ConnectBlock(b, h, b.GetHash(), undo, err)) {
            ADD_FAILURE() << "builder ConnectBlock failed at height " << h
                          << ": " << err;
            break;
        }
        prev_hash = b.GetHash();
        chain.push_back(std::move(b));
    }
    return chain;
}

}  // namespace

// Replaying N valid blocks must reproduce exactly the digest of a directly
// applied set (same blocks, same order, independent instance).
TEST(AssumeUtxoReplay, ReplayReproducesDirectDigest) {
    const auto chain = BuildDeterministicChain(20);
    ASSERT_EQ(chain.size(), 20u);

    // Direct application — the "snapshot creator's" view.
    consensus::ConsensusUTXOSet direct;
    SeedDirect(direct);
    consensus::BlockValidator direct_validator(&direct);
    for (uint32_t i = 0; i < chain.size(); ++i) {
        const uint32_t h = i + 1;
        consensus::BlockUndo undo;
        std::string err;
        ASSERT_TRUE(direct_validator.ConnectBlock(chain[i], h,
                                                  chain[i].GetHash(), undo, err))
            << "height " << h << ": " << err;
    }
    const std::string expected =
        consensus::ComputeUtxoRecordsDigest(direct.GetUTXOs()).GetHex();
    ASSERT_FALSE(direct.GetUTXOs().empty());

    // Replay engine — the verifier's view.
    assumeutxo::AssumeUtxoReplayEngine engine;
    std::string err;
    ASSERT_TRUE(engine.SeedGenesis(SelectedGenesis(), err)) << err;
    for (uint32_t i = 0; i < chain.size(); ++i) {
        const uint32_t h = i + 1;
        ASSERT_TRUE(engine.ConnectAndAdvance(chain[i], h, chain[i].GetHash(), err))
            << "height " << h << ": " << err;
    }
    EXPECT_EQ(engine.RecordsDigestHex(), expected);
    EXPECT_EQ(engine.Height(), 20u);
    EXPECT_EQ(engine.UtxoCount(), direct.GetUTXOs().size());
    EXPECT_FALSE(engine.UtreexoRootHex().empty());
    // ConnectBlock proved computed root == header root at every block, so the
    // tip header's utreexo_root IS the expected final forest root.
    EXPECT_EQ(engine.UtreexoRootHex(), chain.back().header.utreexo_root.GetHex());
}

// A tampered block must fail ConnectBlock with a non-empty error, and the
// engine must stay at the last good height.
//
// Tamper mechanism (genuine ConnectBlock refusal, named per plan): decrement
// the coinbase output value of block at height 5 by 1 una. Lowering the value
// keeps the "coinbase pays too much" rule silent (value < subsidy is legal),
// but changes the coinbase's utreexo leaf hash, so the recomputed forest root
// no longer matches header.utreexo_root — ConnectBlock rejects with
// "bad-utreexo-root (ROOT_MISMATCH)". This is the same consensus commitment
// that catches a content-tampered (poisoned) snapshot during replay.
TEST(AssumeUtxoReplay, TamperedBlockFailsValidation) {
    auto chain = BuildDeterministicChain(10);
    ASSERT_EQ(chain.size(), 10u);

    chain[4].vtx[0].vout[0].value =
        AmountUna::Una(chain[4].vtx[0].vout[0].value.GetUna() - 1);

    chain[4].header.merkle_root = consensus::ComputeMerkleRoot(chain[4].vtx);
    assumeutxo::AssumeUtxoReplayEngine engine;
    std::string err;
    ASSERT_TRUE(engine.SeedGenesis(SelectedGenesis(), err)) << err;
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t h = i + 1;
        ASSERT_TRUE(engine.ConnectAndAdvance(chain[i], h, chain[i].GetHash(), err))
            << "height " << h << ": " << err;
    }
    EXPECT_FALSE(engine.ConnectAndAdvance(chain[4], 5, chain[4].GetHash(), err));
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("bad-utreexo-root"), std::string::npos) << err;
    EXPECT_EQ(engine.Height(), 4u);

    // The engine also refuses non-ascending heights (double-connect guard).
    std::string err2;
    EXPECT_FALSE(engine.ConnectAndAdvance(chain[3], 4, chain[3].GetHash(), err2));
    EXPECT_FALSE(err2.empty());
}

// Genesis coins are part of the committed set (Task 8 e2e finding): seeding
// must add the records to the digest WITHOUT adding utreexo leaves.
// Neuter check (per plan): swapping EXPECT_NE → EXPECT_EQ on RecordsDigestHex
// causes the test to fail (digests differ because b has genesis records, a
// does not), confirming the assertion is live.
TEST(AssumeUtxoReplay, SeedGenesisAddsRecordsNotLeaves) {
    const Block genesis = SelectedGenesis();

    assumeutxo::AssumeUtxoReplayEngine a;  // unseeded
    assumeutxo::AssumeUtxoReplayEngine b;  // seeded
    std::string err;
    ASSERT_TRUE(b.SeedGenesis(genesis, err)) << err;

    // Record was added: digests differ between unseeded and seeded engines.
    EXPECT_NE(a.RecordsDigestHex(), b.RecordsDigestHex());
    // Exactly the genesis coinbase outputs were recorded.
    EXPECT_EQ(b.UtxoCount(), genesis.vtx[0].vout.size());
    // No utreexo leaves were added: forest roots are identical (both empty).
    EXPECT_EQ(a.UtreexoRootHex(), b.UtreexoRootHex());
}

// Promotion inputs: the engine captures undo for the requested tail window only.
TEST(AssumeUtxoReplay, CapturesUndoTailWindow) {
    const auto chain = BuildDeterministicChain(10);
    ASSERT_EQ(chain.size(), 10u);
    assumeutxo::AssumeUtxoReplayEngine engine;
    engine.SetUndoTailWindow(3);   // capture undo for the last 3 connected heights
    std::string err;
    ASSERT_TRUE(engine.SeedGenesis(SelectedGenesis(), err)) << err;
    // genesis pre-applied per engine contract; replay 1..9
    // chain[h-1] is the block built for height h (builder: chain[i] -> height i+1)
    for (uint32_t h = 1; h < chain.size(); ++h) {
        ASSERT_TRUE(engine.ConnectAndAdvance(chain[h-1], h, chain[h-1].GetHash(), err)) << err;
    }
    const auto& tail = engine.UndoTail();          // ordered ascending by height
    ASSERT_EQ(tail.size(), 3u);
    EXPECT_EQ(tail.front().height, 7u);
    EXPECT_EQ(tail.back().height, 9u);
    // CRITICAL memory guard: ConnectBlock attaches a full pre-block UTXO-set
    // snapshot to undo when the backend supports snapshot/restore (~30MB at
    // mainnet scale). The ring must strip it — 1024 retained snapshots would
    // OOM the final pass (~30GB). The flatfile undo format never serializes
    // it; disconnect durability relies on spent_coins + frontier + UD sidecar.
    for (const auto& cu : tail) {
        EXPECT_FALSE(cu.undo.pre_block_snapshot.has_value());
    }
    // Each captured undo must be non-trivial for blocks that spend (our builder's
    // coinbase-only blocks have empty spent sets — assert the struct is present
    // and heights are right; spend-bearing undo content is e2e territory).
}

// Promotion inputs: proven-set access for the bulk coin reconcile.
TEST(AssumeUtxoReplay, ExposesProvenSetAndStateRefs) {
    const auto chain = BuildDeterministicChain(5);
    ASSERT_EQ(chain.size(), 5u);
    assumeutxo::AssumeUtxoReplayEngine engine;
    std::string err;
    ASSERT_TRUE(engine.SeedGenesis(SelectedGenesis(), err)) << err;
    // chain[h-1] is the block built for height h
    for (uint32_t h = 1; h < chain.size(); ++h) {
        ASSERT_TRUE(engine.ConnectAndAdvance(chain[h-1], h, chain[h-1].GetHash(), err)) << err;
    }
    EXPECT_EQ(engine.ProvenUtxos().size(), engine.UtxoCount());
    EXPECT_NE(engine.Forest(), nullptr);
    EXPECT_NE(engine.ShieldedTree(), nullptr);
    EXPECT_NE(engine.ShieldedNullifiers(), nullptr);
    EXPECT_NE(engine.ShieldedAnchors(), nullptr);
}

// Exercise the actual promotion routine with one fully validated block and
// durable flatfile body. This deliberately goes through the replay engine,
// undo-tail persistence, coin reconciliation and the selected RPC gate.
TEST(AssumeUtxoPromotion, PublishesValidatedTipAndSelectedCommitment) {
    const auto blocks = BuildDeterministicChain(1);
    ASSERT_EQ(blocks.size(), 1u);
    const Block genesis = SelectedGenesis();
    const Block& base = blocks.front();

    assumeutxo::AssumeUtxoReplayEngine replay;
    replay.SetUndoTailWindow(1);
    std::string error;
    ASSERT_TRUE(replay.SeedGenesis(genesis, error)) << error;
    ASSERT_TRUE(replay.ConnectAndAdvance(base, 1, base.GetHash(), error)) << error;
    ASSERT_EQ(replay.UndoTail().size(), 1u);

    shielded_store_fixture::TempDir temporary;
    const auto& root = temporary.path;
    ChainDB db;
    ASSERT_EQ(db.init(root / "chaindb"), Status::Ok);
    auto files = std::make_shared<BlockStorage>();
    ASSERT_EQ(files->init(root), Status::Ok);
    const auto token = ChainWriteToken::CreateForTesting();
    ASSERT_EQ(db.putHeader(token, genesis.GetHash(), genesis.header, 0,
                           arith_uint256(1)), Status::Ok);
    ASSERT_EQ(db.putHeightIndex(token, 0, genesis.GetHash()), Status::Ok);
    ASSERT_EQ(db.setTip(token, genesis.GetHash(), 0, arith_uint256(1)), Status::Ok);
    ASSERT_EQ(db.setValidatedTip(token, genesis.GetHash(), 0), Status::Ok);
    ASSERT_EQ(db.putHeader(token, base.GetHash(), base.header, 1,
                           arith_uint256(2)), Status::Ok);
    ChainDB::PersistedHeaderMetadata base_metadata;
    base_metadata.parent_hash = genesis.GetHash();
    base_metadata.height = 1;
    base_metadata.chainwork = arith_uint256(2);
    base_metadata.status_flags = BLOCK_VALID_HEADER;
    ASSERT_EQ(db.putHeaderMetadata(token, base.GetHash(), base_metadata), Status::Ok);
    const auto body_pos = files->writeBlock(base.GetHash(), base);
    ASSERT_EQ(body_pos.status(), Status::Ok);

    auto service = std::make_shared<ChainstateService>();
    service->setChainDB(&db);
    service->setBlockStorage(files);
    service->PersistStoredBodyPosition(base.GetHash(), body_pos.value());
    ASSERT_EQ(service->getBlockByHash(base.GetHash()).status(), Status::Ok);
    CBlockIndex selected(base.header, 1);
    selected.chainwork = ChainworkToHex(arith_uint256(2));
    ShieldedStateStartupTestAccess::BoundaryState(*service, selected, replay);
    ShieldedStateStartupTestAccess::SetPromotionBase(*service, 1, base.GetHash());

    ASSERT_TRUE(ShieldedStateStartupTestAccess::Promote(
        *service, replay, {genesis.GetHash(), base.GetHash()}, error)) << error;
    const auto tip = db.getTip();
    const auto validated = db.getValidatedTip();
    ASSERT_TRUE(tip.ok());
    ASSERT_TRUE(validated.ok());
    EXPECT_EQ(tip->hash, base.GetHash());
    EXPECT_EQ(tip->height, 1);
    EXPECT_EQ(validated->hash, tip->hash);
    EXPECT_EQ(validated->height, tip->height);
    const auto selected_snapshot = service->getUtreexoRpcSnapshot();
    ASSERT_EQ(selected_snapshot.status(), Status::Ok);
    EXPECT_EQ(selected_snapshot->block_hash, base.GetHash());
    EXPECT_EQ(selected_snapshot->height, 1u);

    service->setBlockStorage(nullptr);
    service->setChainDB(nullptr);
    files->close();
    db.close();
}


TEST(AssumeUtxoReplay, RequiresSelectedGenesisAndContiguousIdentity) {
    const auto chain = BuildDeterministicChain(2);
    ASSERT_EQ(chain.size(), 2u);
    assumeutxo::AssumeUtxoReplayEngine engine;
    std::string error;
    const auto empty = engine.RecordsDigestHex();
    EXPECT_FALSE(engine.ConnectAndAdvance(chain[0], 1, chain[0].GetHash(), error));
    EXPECT_EQ(error, "replay requires seeded selected genesis");
    auto wrong = SelectedGenesis();
    wrong.vtx.front().vout.front().value = AmountUna::Una(1);
    EXPECT_FALSE(engine.SeedGenesis(wrong, error));
    EXPECT_EQ(engine.RecordsDigestHex(), empty);
    wrong = SelectedGenesis();
    ++wrong.header.nonce;
    EXPECT_FALSE(engine.SeedGenesis(wrong, error));
    ASSERT_TRUE(engine.SeedGenesis(SelectedGenesis(), error)) << error;
    const auto baseline = engine.RecordsDigestHex();
    EXPECT_FALSE(engine.SeedGenesis(SelectedGenesis(), error));
    EXPECT_FALSE(engine.ConnectAndAdvance(chain[1], 2, chain[1].GetHash(), error));
    EXPECT_FALSE(engine.ConnectAndAdvance(chain[0], 1, uint256{}, error));
    wrong = chain[0];
    wrong.header.prev_block_hash = uint256{};
    EXPECT_FALSE(engine.ConnectAndAdvance(wrong, 1, wrong.GetHash(), error));
    wrong = chain[0];
    wrong.vtx.front().vout.front().value = AmountUna::Una(1);
    EXPECT_FALSE(engine.ConnectAndAdvance(wrong, 1, wrong.GetHash(), error));
    EXPECT_EQ(error, "replay block identity, parent or Merkle mismatch");
    EXPECT_EQ(engine.Height(), 0u);
    EXPECT_EQ(engine.RecordsDigestHex(), baseline);
    ASSERT_TRUE(engine.ConnectAndAdvance(chain[0], 1, chain[0].GetHash(), error)) << error;
}

TEST(AssumeUtxoReplay, OwnsHeaderValidationBeforeCoinEffects) {
    const auto chain = BuildDeterministicChain(2);
    ASSERT_EQ(chain.size(), 2u);
    assumeutxo::AssumeUtxoReplayEngine engine;
    std::string error;
    ASSERT_TRUE(engine.SeedGenesis(SelectedGenesis(), error)) << error;
    const auto baseline = engine.RecordsDigestHex();
    for (int field = 0; field < 3; ++field) {
        auto wrong = chain[0];
        if (field == 0) wrong.header.version = 0;
        if (field == 1) wrong.header.timestamp = SelectedGenesis().header.timestamp;
        if (field == 2) wrong.header.difficulty = 0;
        EXPECT_FALSE(engine.ConnectAndAdvance(wrong, 1, wrong.GetHash(), error));
        EXPECT_EQ(error, "replay header validation failed");
        EXPECT_EQ(engine.RecordsDigestHex(), baseline);
        EXPECT_EQ(engine.Height(), 0u);
    }
    ASSERT_TRUE(engine.ConnectAndAdvance(chain[0], 1, chain[0].GetHash(), error)) << error;
    ASSERT_TRUE(engine.ConnectAndAdvance(chain[1], 2, chain[1].GetHash(), error)) << error;
}

TEST(AssumeUtxoReplay, TimeLocksUseOwnedAncestryWithoutGlobalIndex) {
    const uint32_t saved = MutableParams().contextual_locks_activation_height;
    struct Restore { uint32_t value; ~Restore() { MutableParams().contextual_locks_activation_height = value; } } restore{saved};
    MutableParams().contextual_locks_activation_height = 1;
    const auto chain = BuildDeterministicChain(102);
    ASSERT_EQ(chain.size(), 102u);
    assumeutxo::AssumeUtxoReplayEngine engine;
    std::string error;
    ASSERT_TRUE(engine.SeedGenesis(SelectedGenesis(), error)) << error;
    for (uint32_t h = 1; h <= 101; ++h)
        ASSERT_TRUE(engine.ConnectAndAdvance(chain[h-1], h, chain[h-1].GetHash(), error)) << error;
    const auto before = engine.RecordsDigestHex();
    auto block = chain[101];
    Transaction spend;
    spend.version = 2;
    TxInput input;
    input.prevout.txid = chain.front().vtx.front().GetTxid();
    input.prevout.vout = 0;
    input.sequence = (1U << 22) | 65535U;
    spend.vin.push_back(input);
    spend.vout.push_back(chain.front().vtx.front().vout.front());
    block.vtx.push_back(spend);
    block.header.merkle_root = consensus::ComputeMerkleRoot(block.vtx);
    EXPECT_FALSE(engine.ConnectAndAdvance(block, 102, block.GetHash(), error));
    EXPECT_NE(error.find("non-final-relative-time-lock"), std::string::npos) << error;
    EXPECT_EQ(engine.RecordsDigestHex(), before);
    EXPECT_EQ(engine.Height(), 101u);
    block.vtx.back().vin.front().sequence = UINT32_MAX - 1;
    block.vtx.back().lockTime = static_cast<uint32_t>(chain[95].header.timestamp);
    block.header.merkle_root = consensus::ComputeMerkleRoot(block.vtx);
    EXPECT_FALSE(engine.ConnectAndAdvance(block, 102, block.GetHash(), error));
    EXPECT_NE(error.find("non-final-absolute-lock"), std::string::npos) << error;
    EXPECT_EQ(engine.RecordsDigestHex(), before);
    block.vtx.back().vin.front().sequence = 1U << 22;
    block.vtx.back().lockTime = 0;
    block.header.merkle_root = consensus::ComputeMerkleRoot(block.vtx);
    EXPECT_FALSE(engine.ConnectAndAdvance(block, 102, block.GetHash(), error));
    // A mature time lock reaches mandatory script validation; the unsigned
    // fixture must still refuse and leave the actual replay state unchanged.
    EXPECT_NE(error.find("Script validation failed"), std::string::npos) << error;
    EXPECT_EQ(engine.RecordsDigestHex(), before);
    ASSERT_TRUE(engine.ConnectAndAdvance(chain[101], 102, chain[101].GetHash(), error)) << error;


}


TEST(SelectedWalletHistory, ValidatesBeforeEffectsAndUsesOwnedBodies) {
    const auto dir=std::filesystem::temp_directory_path()/("selected_wallet_history_"+std::to_string(TestProcessId()));
    std::filesystem::create_directories(dir);
    WalletManager wallet(dir/"wallet"); wallet.create("selected"); wallet.open("selected");
    auto blocks=BuildDeterministicChain(3); ASSERT_EQ(blocks.size(),3u);
    wallet.addWatchScript(blocks.front().vtx.front().vout.front().scriptPubKey,"m/84'/1'/0'/0/0",false);
    auto sql=[&](const char* statement) { ASSERT_EQ(sqlite3_exec(wallet.getCurrentDatabase(),statement,nullptr,nullptr,nullptr),SQLITE_OK); };
    auto count=[&]() {
        sqlite3_stmt* st=nullptr;
        if(sqlite3_prepare_v2(wallet.getCurrentDatabase(),"SELECT COUNT(*) FROM utxos",-1,&st,nullptr)!=SQLITE_OK) throw std::runtime_error("query");
        std::unique_ptr<sqlite3_stmt,decltype(&sqlite3_finalize)> row(st,sqlite3_finalize);
        if(sqlite3_step(st)!=SQLITE_ROW) throw std::runtime_error("row");
        return sqlite3_column_int64(st,0);
    };
    ChainDB db; ASSERT_EQ(db.init(dir/"chain"),Status::Ok);
    const auto token=ChainWriteToken::CreateForTesting();
    auto store=[&](const Block& body,uint32_t h) {
        EXPECT_EQ(db.putBlock(token,body.GetHash(),body),Status::Ok);
        EXPECT_EQ(db.putHeader(token,body.GetHash(),body.header,h,arith_uint256(h+1)),Status::Ok);
    };
    store(SelectedGenesis(),0);
    for(uint32_t i=0;i<blocks.size();++i)store(blocks[i],i+1);
    CBlockIndex tip(blocks.back().header,3);
    ASSERT_EQ(db.setTip(token,tip.hash,3,arith_uint256(4)),Status::Ok);
    ASSERT_EQ(db.setValidatedTip(token,tip.hash,3),Status::Ok);
    ChainstateService service; service.setChainDB(&db); ShieldedStateStartupTestAccess::Select(service,tip);
    std::string error;
    { const auto lease=wallet.AcquireDatabaseLease();
      EXPECT_FALSE(service.RescanWalletFromSelectedHistory(wallet,0,0,&error));
      EXPECT_EQ(error,"selected-history-wallet-ownership-unavailable"); }
    EXPECT_EQ(count(),0);
    // Height indices deliberately point elsewhere. Actual ancestry is by hash.
    ASSERT_EQ(db.putHeightIndex(token,1,SelectedGenesis().GetHash()),Status::Ok);
    auto corrupt=blocks[0];corrupt.vtx[0].vout[0].value=AmountUna::Una(1);
    ASSERT_EQ(db.putBlock(token,blocks[0].GetHash(),corrupt),Status::Ok);
    EXPECT_FALSE(service.RescanWalletFromSelectedHistory(wallet,0,0,&error));
    EXPECT_EQ(error,"selected-history-consensus-validation-failed");EXPECT_EQ(count(),0);
    store(blocks[0],1);
    // A selected, internally identified body must still pass actual consensus.
    auto invalid=blocks.back();invalid.header.utreexo_root.SetNull();store(invalid,3);
    tip=CBlockIndex(invalid.header,3);ShieldedStateStartupTestAccess::Select(service,tip);
    ASSERT_EQ(db.setTip(token,tip.hash,3,arith_uint256(4)),Status::Ok);
    ASSERT_EQ(db.setValidatedTip(token,tip.hash,3),Status::Ok);
    EXPECT_FALSE(service.RescanWalletFromSelectedHistory(wallet,0,0,&error));
    EXPECT_EQ(error,"selected-history-consensus-validation-failed");EXPECT_EQ(count(),0);
    tip=CBlockIndex(blocks.back().header,3);ShieldedStateStartupTestAccess::Select(service,tip);
    ASSERT_EQ(db.setTip(token,tip.hash,3,arith_uint256(4)),Status::Ok);
    ASSERT_EQ(db.setValidatedTip(token,tip.hash,3),Status::Ok);
    struct Observe { ChainstateService* service; ChainDB* db; const Block* corrupt; bool ran=false,unlocked=false; } observe{&service,&db,&corrupt};
    sqlite3_set_authorizer(wallet.getCurrentDatabase(),[](void* opaque,int action,const char* table,const char*,const char*,const char*) {
        auto& o=*static_cast<Observe*>(opaque);
        if(!o.ran && action==SQLITE_READ && table && std::string_view(table)=="watch_scripts") {
            o.ran=true;
            o.unlocked=std::async(std::launch::async,[&]{return ShieldedStateStartupTestAccess::TryChain(*o.service);}).get();
            // Mutate backing storage after acquisition: wallet effects must use
            // the owned, already validated body, not read the database again.
            if(o.db->putBlock(ChainWriteToken::CreateForTesting(),o.corrupt->GetHash(),*o.corrupt)!=Status::Ok) return SQLITE_DENY;
        }
        return SQLITE_OK;
    },&observe);
    EXPECT_EQ(service.RescanWalletFromSelectedHistory(wallet,0,0,&error),std::optional<uint32_t>(3))<<error;
    sqlite3_set_authorizer(wallet.getCurrentDatabase(),nullptr,nullptr);
    EXPECT_TRUE(observe.ran);EXPECT_TRUE(observe.unlocked);EXPECT_EQ(count(),1);
    EXPECT_EQ(wallet.getCurrentBlockchainHeight(),3u);
    const auto recovered_history=wallet.getTransactionHistory();
    ASSERT_EQ(recovered_history.size(),1u);
    EXPECT_EQ(recovered_history.front().txid,blocks.front().vtx.front().GetTxid().AsUint256().GetHex());
    EXPECT_TRUE(recovered_history.front().is_coinbase);
    EXPECT_EQ(recovered_history.front().confirmations,3);
    store(blocks[0],1);
    wallet.open("selected");
    EXPECT_EQ(service.RescanWalletFromSelectedHistory(wallet,0,0,&error),std::optional<uint32_t>(3))<<error;
    EXPECT_EQ(count(),1);
    sql("CREATE TRIGGER selected_fail BEFORE UPDATE ON sync_meta BEGIN SELECT RAISE(ABORT,'fixture'); END;");
    EXPECT_FALSE(service.RescanWalletFromSelectedHistory(wallet,0,0,&error));
    EXPECT_EQ(count(),1);
    sql("DROP TRIGGER selected_fail;");
    EXPECT_EQ(service.RescanWalletFromSelectedHistory(wallet,0,0,&error),std::optional<uint32_t>(3))<<error;
}


#ifdef DINERO_TEST_ORCHARD_ORIGIN
TEST(RuntimeOriginProjection, BindsCapturedWalletAndScriptDomain) {
    const auto dir=std::filesystem::temp_directory_path()/("origin_wallet_domain_"+std::to_string(TestProcessId()));
    WalletManager wallet(dir);wallet.create("origin");wallet.open("origin");
    const auto session=wallet.AcquireDatabaseLease()->Session();
    EXPECT_THROW(RuntimeOriginProjectionTestAccess::CaptureBudget(wallet,session,128*1024*1024+1),
        std::runtime_error);
    {const auto lease=wallet.AcquireDatabaseLease();
     EXPECT_THROW(RuntimeOriginProjectionTestAccess::Capture(wallet,session),std::runtime_error);}
    auto p=RuntimeOriginProjectionTestAccess::Capture(wallet,session);
    EXPECT_NO_THROW(RuntimeOriginProjectionTestAccess::Check(wallet,*p));
    wallet.addWatchScript({0,20,1,2,3},"fixture-domain-path",false);
    EXPECT_THROW(RuntimeOriginProjectionTestAccess::Check(wallet,*p),std::runtime_error);
    p=RuntimeOriginProjectionTestAccess::Capture(wallet,session);
    EXPECT_NO_THROW(RuntimeOriginProjectionTestAccess::Check(wallet,*p));
    wallet.open("origin");
    EXPECT_THROW(RuntimeOriginProjectionTestAccess::Check(wallet,*p),std::runtime_error);
}

// Wallet creation asks for the verified history again for a bounded time when
// a block is delivered during the read (runtime_replay_retry.h).
TEST(RuntimeReplayRetry, AsksAgainOnlyWhileItCanWinAndOnlyForABoundedTime) {
    using Result=StatusOr<int>;
    using Ms=std::chrono::milliseconds;
    struct Run { std::vector<Status> answers; bool built=true; Ms per_read{0}; };
    const auto run=[](Run plan,int* reads,Ms* waited){
        Ms clock{0};*reads=0;*waited=Ms{0};
        return dinero::ReadRuntimeReplayWithRetry(
            [&]()->Result{
                const size_t i=std::min<size_t>(size_t((*reads)++),plan.answers.size()-1);
                clock+=plan.per_read;
                return plan.answers[i]==Status::Ok?Result(7):Result(plan.answers[i]);},
            [&]{return plan.built;},
            [&]{return std::chrono::steady_clock::time_point(clock);},
            [&](Ms pause){clock+=pause;*waited+=pause;});
    };
    int reads=0;Ms waited{0};
    // The first attempt wins: nothing else happens.
    EXPECT_TRUE(run({{Status::Ok}},&reads,&waited).ok());
    EXPECT_EQ(reads,1);EXPECT_EQ(waited,Ms{0});
    // A block landed during the read, three times; the fourth attempt wins (the case seen live, once a minute for nine minutes).
    auto won=run({{Status::Invalid,Status::Invalid,Status::Invalid,Status::Ok}},&reads,&waited);
    ASSERT_TRUE(won.ok());EXPECT_EQ(*won,7);
    EXPECT_EQ(reads,4);EXPECT_EQ(waited,Ms{750});
    // Nothing verified and built yet: asking again cannot win, so the caller is told at once.
    EXPECT_EQ(run({{Status::Invalid},false},&reads,&waited).status(),Status::Invalid);
    EXPECT_EQ(reads,1);EXPECT_EQ(waited,Ms{0});
    // A hard failure is the answer, not something to ask again.
    EXPECT_EQ(run({{Status::Corruption}},&reads,&waited).status(),Status::Corruption);
    EXPECT_EQ(reads,1);
    EXPECT_EQ(run({{Status::Invalid,Status::Internal,Status::Ok}},&reads,&waited).status(),Status::Internal);
    EXPECT_EQ(reads,2);
    // Never winning: about ten seconds of asking, then the refusal.
    EXPECT_EQ(run({{Status::Invalid}},&reads,&waited).status(),Status::Invalid);
    EXPECT_EQ(waited,Ms{10000});EXPECT_EQ(reads,41);
    // The first attempt may be the long build and is not counted against the time.
    EXPECT_TRUE(run({{Status::Invalid,Status::Ok},true,Ms{60000}},&reads,&waited).ok());
    EXPECT_EQ(reads,2);
    // But if every further attempt is itself that long (the kept history was lost), one more is all that is tried.
    EXPECT_EQ(run({{Status::Invalid},true,Ms{60000}},&reads,&waited).status(),Status::Invalid);
    EXPECT_EQ(reads,2);
}

// The retained phone replay is kept when a block arrives while a reader holds
// it (retained_replay_policy.h). It used to be dropped and rebuilt: seven
// minutes on a phone, on every block, so a wallet never finished recovery.
TEST(RetainedReplayPolicy, AHeldReplayIsKeptNotRebuilt) {
    using A=RetainedReplayAction;
    // Still at the head: handed out as it is, however long it has been held.
    EXPECT_EQ(WhenRetainedReplayIsHeld(true,0),A::ReturnCurrent);
    EXPECT_EQ(WhenRetainedReplayIsHeld(true,kRetainedReplayHeldRefusals+5),A::ReturnCurrent);
    // Held and a block has arrived: kept, and the caller retries.
    EXPECT_EQ(WhenRetainedReplayIsHeld(false,0),A::KeepAndRetry);
    EXPECT_EQ(WhenRetainedReplayIsHeld(false,kRetainedReplayHeldRefusals-1),A::KeepAndRetry);
    // A holder that never lets go does not block the wallet for ever.
    EXPECT_EQ(WhenRetainedReplayIsHeld(false,kRetainedReplayHeldRefusals),A::DropAndRebuild);
    EXPECT_EQ(WhenRetainedReplayIsHeld(false,3,3),A::DropAndRebuild);
    // The same refusal, repeating, is said again with its count.
    EXPECT_FALSE(RepeatedRefusalIsLogged(1));EXPECT_FALSE(RepeatedRefusalIsLogged(9));
    EXPECT_TRUE(RepeatedRefusalIsLogged(10));EXPECT_TRUE(RepeatedRefusalIsLogged(100));
    EXPECT_FALSE(RepeatedRefusalIsLogged(999));EXPECT_TRUE(RepeatedRefusalIsLogged(1000));
    EXPECT_FALSE(RepeatedRefusalIsLogged(1500));EXPECT_TRUE(RepeatedRefusalIsLogged(987000));
}

TEST(SnapshotWalletBirth, FirstRunRefusesABirthBelowTheSnapshotBase) {
    // A first run from a snapshot must not seal a placeholder birth: 0 before
    // the snapshot loads, or a height not yet advanced to the base after it.
    // Such a wallet sits below the base, where neither the Orchard receiver
    // check nor the snapshot-base origin applies, and never recovers.
    using State=ChainstateService::SnapshotBootstrapState;
    constexpr uint32_t base=161527;
    for(const uint32_t birth:{0u,1u,base-1,base,base+1,200000u}) {
        EXPECT_TRUE(ChainstateService::WalletBirthPrecedesSnapshot(State::Pending,base,birth)) << birth;
        EXPECT_TRUE(ChainstateService::WalletBirthPrecedesSnapshot(State::Loading,base,birth)) << birth;
        // Pending refuses without needing to read the base height.
        EXPECT_TRUE(ChainstateService::WalletBirthPrecedesSnapshot(State::Pending,0,birth)) << birth;
    }
    EXPECT_TRUE(ChainstateService::WalletBirthPrecedesSnapshot(State::Loaded,base,0));
    EXPECT_TRUE(ChainstateService::WalletBirthPrecedesSnapshot(State::Loaded,base,base-1));
    EXPECT_FALSE(ChainstateService::WalletBirthPrecedesSnapshot(State::Loaded,base,base));
    EXPECT_FALSE(ChainstateService::WalletBirthPrecedesSnapshot(State::Loaded,base,base+1));
    // No snapshot bootstrap (full sync, regtest, existing datadir) or a
    // snapshot that fell back to full sync: a low birth is a real birth.
    for(const uint32_t birth:{0u,1u,base-1,base}) {
        EXPECT_FALSE(ChainstateService::WalletBirthPrecedesSnapshot(State::Inactive,base,birth)) << birth;
        EXPECT_FALSE(ChainstateService::WalletBirthPrecedesSnapshot(State::Fallback,base,birth)) << birth;
        EXPECT_FALSE(ChainstateService::WalletBirthPrecedesSnapshot(State::Inactive,0,birth)) << birth;
    }
}

TEST(RuntimeOriginProjection, SnapshotBaseOriginAcceptsOnlyTheBaseSuccessor) {
    // A full-v6 snapshot outbox starts at base+1. Only that exact Connect,
    // child of the authenticated base and above activation, may root an
    // empty-prefix origin; the activation rule stays exact.
    constexpr uint32_t activation=150000,base=155650;
    const uint256 base_block=uint256::FromHexUnsafe(std::string(63,'0')+"7");
    const auto event=[&](uint64_t sequence,uint64_t height,const uint256& parent,RuntimeBlockDirection direction){
        RuntimeOutboxEvent e;e.cursor.sequence=sequence;e.direction=direction;
        e.context.height=height;e.context.activation_height=activation;e.context.parent_hash=parent;return e;
    };
    const auto set=[&](const RuntimeOutboxEvent& e,uint32_t h,const uint256& b){
        auto p=RuntimeOriginProjectionTestAccess::Create({0,20,1});p->SetFirstSnapshotBaseEvent(e,h,b);
    };
    const auto ok=event(1,base+1,base_block,RuntimeBlockDirection::Connect);
    EXPECT_NO_THROW(set(ok,base,base_block));
    EXPECT_THROW(set(event(1,base+2,base_block,RuntimeBlockDirection::Connect),base,base_block),std::runtime_error);
    EXPECT_THROW(set(event(1,base,base_block,RuntimeBlockDirection::Connect),base,base_block),std::runtime_error);
    EXPECT_THROW(set(event(1,base+1,uint256{},RuntimeBlockDirection::Connect),base,base_block),std::runtime_error);
    EXPECT_THROW(set(event(2,base+1,base_block,RuntimeBlockDirection::Connect),base,base_block),std::runtime_error);
    EXPECT_THROW(set(event(1,base+1,base_block,RuntimeBlockDirection::Disconnect),base,base_block),std::runtime_error);
    EXPECT_THROW(set(ok,base,uint256{}),std::runtime_error);
    // A "base" at or below activation is the activation rule's case, not this one.
    EXPECT_THROW(set(event(1,activation,base_block,RuntimeBlockDirection::Connect),activation-1,base_block),
        std::runtime_error);
    {auto p=RuntimeOriginProjectionTestAccess::Create({0,20,1});p->SetFirstSnapshotBaseEvent(ok,base,base_block);
     EXPECT_THROW(p->SetFirstSnapshotBaseEvent(ok,base,base_block),std::runtime_error);
     EXPECT_THROW(p->SetFirstEvent(event(1,activation,base_block,RuntimeBlockDirection::Connect)),std::runtime_error);}
    // The activation rule still refuses the snapshot successor.
    {auto p=RuntimeOriginProjectionTestAccess::Create({0,20,1});
     EXPECT_THROW(p->SetFirstEvent(ok),std::runtime_error);}
}

TEST(RuntimeOriginProjection, KeepsSpentCoinsAndExactTransactionHistory) {
    // Projection arithmetic only. Consensus authorization is tested separately
    // by the existing owned replay suite; these spends are deliberately unsigned.
    auto source=BuildDeterministicChain(3);ASSERT_EQ(source.size(),3u);
    const auto owned=source[0].vtx[0].vout[0].scriptPubKey;
    auto p=RuntimeOriginProjectionTestAccess::Create(owned);
    RuntimeOriginProjectionTestAccess::Append(*p,source[0],1);
    const auto point=TxOutPoint{source[0].vtx[0].GetTxid(),0};
    const auto amount=source[0].vtx[0].vout[0].value.GetUna();
    Transaction self;self.version=2;TxInput input;input.prevout=point;self.vin.push_back(input);
    TxOutput change;change.value=AmountUna::Una(amount-100);change.scriptPubKey=owned;self.vout.push_back(change);
    auto replacement=source[1];replacement.vtx.push_back(self);
    RuntimeOriginProjectionTestAccess::Append(*p,replacement,2);
    ASSERT_EQ(p->Coins().size(),2u);ASSERT_TRUE(p->Coins().at(point).spent);
    EXPECT_EQ(p->Coins().at(point).spent->txid,self.GetTxid());
    EXPECT_EQ(p->Coins().at(point).spent->height,2u);
    EXPECT_EQ(p->Coins().at(point).spent->time,uint64_t(replacement.header.timestamp));
    ASSERT_EQ(p->Transactions().size(),2u);
    EXPECT_EQ(p->Transactions()[1].credited,amount-100);
    EXPECT_EQ(p->Transactions()[1].debited,amount);
    EXPECT_EQ(p->Transactions()[1].transaction.Serialize(TxSerializationMode::WithWitness),self.Serialize(TxSerializationMode::WithWitness));
    auto outgoing=self;outgoing.vin[0].prevout={self.GetTxid(),0};
    outgoing.vout[0].scriptPubKey=source[2].vtx[0].vout[0].scriptPubKey;
    auto last=source[2];last.vtx.push_back(outgoing);
    RuntimeOriginProjectionTestAccess::Append(*p,last,3);
    ASSERT_EQ(p->Transactions().size(),3u);EXPECT_EQ(p->Transactions().back().credited,0u);
    EXPECT_EQ(p->Transactions().back().debited,amount-100);
    EXPECT_TRUE(p->Coins().at({self.GetTxid(),0}).spent.has_value());
    EXPECT_THROW(RuntimeOriginProjectionTestAccess::Append(*p,last,3),std::runtime_error);
    auto unsupported=source[0];unsupported.vtx[0].vout[0].is_confidential=true;
    auto other=RuntimeOriginProjectionTestAccess::Create(owned);
    EXPECT_THROW(RuntimeOriginProjectionTestAccess::Append(*other,unsupported,1),std::runtime_error);
}
TEST(RuntimeOriginProjection, ArchivalBudgetRequiresExplicitBoundedSelection) {
    auto source=BuildDeterministicChain(1);ASSERT_EQ(source.size(),1u);
    const auto owned=source[0].vtx[0].vout[0].scriptPubKey;
    constexpr size_t compact_limit=64*1024*1024;
    auto compact=RuntimeOriginProjectionTestAccess::Create(owned);
    // Phone recovery defaults to 128 MiB; this case exercises an explicit
    // narrower archival budget passed by a caller.
    RuntimeOriginProjectionTestAccess::SetMaterialBudget(*compact,compact_limit);
    RuntimeOriginProjectionTestAccess::SetRetainedCharge(*compact,compact_limit-1);
    EXPECT_THROW(RuntimeOriginProjectionTestAccess::Append(*compact,source[0],1),
        RuntimeWalletCoverageMaterialLimit);
    auto archival=RuntimeOriginProjectionTestAccess::Create(owned);
    RuntimeOriginProjectionTestAccess::SetRetainedCharge(*archival,compact_limit-1);
    RuntimeOriginProjectionTestAccess::SetMaterialBudget(*archival,128*1024*1024);
    EXPECT_NO_THROW(RuntimeOriginProjectionTestAccess::Append(*archival,source[0],1));
    EXPECT_EQ(archival->Transactions().size(),1u);
}

TEST(RuntimeOriginProjection, PhoneRecoveryMaterialBoundIs128MiB) {
    auto source=BuildDeterministicChain(1);ASSERT_EQ(source.size(),1u);
    const auto owned=source[0].vtx[0].vout[0].scriptPubKey;
    auto within=RuntimeOriginProjectionTestAccess::Create(owned);
    RuntimeOriginProjectionTestAccess::SetRetainedCharge(*within,64*1024*1024);
    EXPECT_NO_THROW(RuntimeOriginProjectionTestAccess::Append(*within,source[0],1));
    EXPECT_EQ(within->Transactions().size(),1u);
    auto over=RuntimeOriginProjectionTestAccess::Create(owned);
    RuntimeOriginProjectionTestAccess::SetRetainedCharge(*over,128*1024*1024-1);
    EXPECT_THROW(RuntimeOriginProjectionTestAccess::Append(*over,source[0],1),std::runtime_error);
}

#else
TEST(RuntimeOriginProjection, UnavailableWithoutBackend) {
    ChainstateService service;
    WalletManager wallet(std::filesystem::temp_directory_path()/("origin_backend_off_"+std::to_string(TestProcessId())));
    // No wallet or chain is opened: the absent implementation must refuse
    // without acquiring either source or silently constructing a projection.
    const auto origin=service.getRuntimeWalletOrigin(wallet,0);
    EXPECT_FALSE(origin.ok());
    EXPECT_EQ(origin.status(),Status::Internal);
}
#endif

#include "selected_parent_history_checks.h"
#include "orchard_parent_replay_checks.h"
#include "orchard_parent_funded_replay_checks.h"
#include "orchard_parent_service_checks.h"
#include "orchard_first_boundary_checks.h"
#include "orchard_selected_admission_checks.h"
#include "orchard_typed_selection_checks.h"
#include "orchard_mining_template_checks.h"
#include "orchard_parent_guard_checks.h"
#include "orchard_parent_drain_checks.h"
#include "orchard_raw_ingress_checks.h"
#include "orchard_mining_rpc_checks.h"
#include "orchard_embedded_mining_checks.h"
#include "orchard_canonical_pool_checks.h"
#include "orchard_parent_ingress_checks.h"
#include "orchard_parent_activation_checks.h"
#include "orchard_parent_retry_checks.h"
#include "orchard_parent_plan_checks.h"
#include "orchard_block_rpc_checks.h"
#include "orchard_cycle_checks.h"
#include "orchard_header_rpc_checks.h"

}  // namespace dinero

#ifdef DINERO_TEST_ORCHARD_HTTP_TRANSPORT
#include "../../qt/tests/orchard_http_transport_adapter.h"
#endif

#ifdef DINERO_TEST_REAL_CORE_HANDOFF
namespace dinero {void GenerateCompletedActivationFixtures();void GenerateSdkActivationFixture();void DiagnoseCompletedActivationRows();}
#endif
int main(int argc, char** argv) {
    dinero::SelectParams(dinero::Chain::REGTEST);  // utreexo active from genesis on all nets
    // state_commitment_v1: dormant for this suite — its blocks are hand-built
    // without coinbase DNRS commitments and its subject is replay digest
    // equivalence, not commitment enforcement (which the state-commitment
    // suites and the forged-snapshot e2e exercise on the active default).
    if (std::getenv("DINERO_SDK_V5_ACTIVATION_FIXTURE")) {
        // Test-only old-profile producer: the real SDK consumer below selects
        // the H1 rule while importing this pre-Orchard v5 parent.
        dinero::MutableParams().state_commitment_activation_height = 1;
        dinero::MutableParams().coinbase_structure_activation_height = UINT32_MAX;
    } else {
        dinero::MutableParams().state_commitment_activation_height = UINT32_MAX;
    }
    ::testing::InitGoogleTest(&argc, argv);
#ifdef DINERO_TEST_REAL_CORE_HANDOFF
    if(argc==2&&std::string(argv[1])=="--export-sdk-activation-fixture") {
        dinero::GenerateSdkActivationFixture();return ::testing::UnitTest::GetInstance()->Passed()?0:1;
    }
    if(argc==2&&std::string(argv[1])=="--export-completed-activation-fixtures") {
        dinero::GenerateCompletedActivationFixtures();return ::testing::UnitTest::GetInstance()->Passed()?0:1;
    }
    if(argc==2&&std::string(argv[1])=="--diagnose-completed-activation-rows") {
        dinero::DiagnoseCompletedActivationRows();return ::testing::UnitTest::GetInstance()->Passed()?0:1;
    }
#endif
#ifdef DINERO_TEST_ORCHARD_HTTP_TRANSPORT
    if (::testing::GTEST_FLAG(filter)=="OrchardHttpTransport.*")
        return OrchardHttpTransportTest::RunWithApplication([] { return RUN_ALL_TESTS(); });
#endif
    return RUN_ALL_TESTS();
}

#include "orchard_transaction_rpc_checks.h"

#include "operator_status_owner_checks.h"

#include "orchard_block_serving_checks.h"

#include "orchard_disk_readmission_checks.h"

#include "orchard_queued_ingress_checks.h"

#include "orchard_download_drain_checks.h"

#include "orchard_block_relay_checks.h"

#include "orchard_network_routing_checks.h"
#include "canonical_only_queue_checks.h"
#include "orchard_fork_intake_checks.h"

#include "orchard_block_announcement_checks.h"

#include "orchard_reorg_readmission_checks.h"
#include "orchard_typed_fork_checks.h"
#include "orchard_refusal_checks.h"
#include "orchard_fork_baseline_checks.h"
#include "orchard_proof_handoff_checks.h"
#include "orchard_extension_checks.h"
#include "orchard_detached_mining_checks.h"
#include "orchard_history_capture_checks.h"
#include "orchard_parent_catalog_checks.h"
#include "orchard_branch_ancestry_checks.h"

#include "wallet_service_owner_checks.h"
#include "wallet_catchup_checks.h"

#include "chainstate_wallet_index_owner_checks.h"
#include "wallet_restore_preflight_checks.h"
#include "snapshot_wallet_source_checks.h"
#include "stateful_snapshot_cache_checks.h"

#include "wallet_canonical_recovery_checks.h"
#ifdef DINERO_TEST_ORCHARD_ORIGIN
#include "wallet_v3_recovery_route_checks.h"
#endif
#include "wallet_v3_maintenance_checks.h"
#include "orchard_rpc_binding_fixture.h"
#include "orchard_account_issuance_checks.h"
#include "runtime_delivery_worker_checks.h"
#include "runtime_notification_composition_checks.h"
#include "vault_canonical_observation_checks.h"

#include "vault_runtime_owner_checks.h"
#include "vault_staged_state_checks.h"
#include "vault_selected_snapshot_checks.h"
#include "vault_withdrawal_identity_checks.h"
#include "vault_rpc_input_checks.h"
#include "vault_ledger_read_checks.h"
#include "vault_ledger_append_checks.h"

#include "vault_wallet_observation_checks.h"
#include "snapshot_wallet_recovery_checks.h"
#include "vault_runtime_restore_guard_checks.h"

#include "vault_state_snapshot_checks.h"
#include "vault_state_store_checks.h"
#include "vault_operator_binding_checks.h"
#include "vault_runtime_attachment_checks.h"

#include "vault_explicit_creation_checks.h"
#include "vault_creation_anchor_checks.h"

#include "pool_orphan_accounting_checks.h"

#include "pool_round_owner_checks.h"

#include "pool_allocation_owner_checks.h"

#include "pool_calculation_inputs_checks.h"

#include "pool_calculation_arithmetic_checks.h"

#include "pool_payment_lifetime_checks.h"

#include "pool_payout_inventory_checks.h"

#include "pool_config_owner_checks.h"

#include "pool_allocation_origin_checks.h"

#include "pool_payment_funding_checks.h"
#include "daemon/wallet_input_proof_source.h"
#include "wallet_funding_download_checks.h"

#include "pool_payment_settlement_checks.h"

#include "pool_block_source_checks.h"

#include "pool_genesis_source_checks.h"

#include "vault_canonical_withdrawal_checks.h"
#include "wallet_pending_baseline_checks.h"

#include "runtime_legacy_consumer_absence_checks.h"

#include "orchard_account_creation_checks.h"
#ifdef DINERO_TEST_ORCHARD_ORIGIN
// Uses CanonicalRecoveryFixture and the v3 route helpers (Orchard-origin only).
#include "wallet_v3_native_orchard_checks.h"
#endif
#include "orchard_detached_read_checks.h"

#include "orchard_catalog_issuance_checks.h"

#include "orchard_catalog_recovery_checks.h"

#include "orchard_spend_owner_checks.h"

#include "orchard_service_proofs_checks.h"

#include "orchard_operation_status_checks.h"

#include "orchard_proof_retention_checks.h"
#include "orchard_proof_capacity_checks.h"
#include "orchard_proof_owner_checks.h"
#include "orchard_spend_request_checks.h"
#include "orchard_proof_finalization_checks.h"

#include "orchard_spend_rpc_checks.h"
#ifdef DINERO_TEST_ORCHARD_ORIGIN
// Uses ServiceProofTerminal and the v3 route helpers (Orchard-origin only).
#include "wallet_v3_native_orchard_spend_checks.h"
#include "orchard_light_reads_checks.h"
#include "wallet_v3_native_restore_checks.h"
#include "wallet_v3_native_p2mr_pool_checks.h"
#include "wallet_v3_native_swap_checks.h"
#endif

#include "orchard_finish_rpc_checks.h"

#include "orchard_ownership_inventory_checks.h"
#include "wallet_shared_reservations_checks.h"
#include "wallet_shield_reservations_checks.h"
#include "wallet_shield_rpc_checks.h"
#include "orchard_request_error_checks.h"
#include "wallet_shield_history_checks.h"
#include "wallet_script_coverage_checks.h"

#include "wallet_shield_maturity_checks.h"

#include "wallet_shield_bip84_checks.h"
#include "wallet_historical_discovery_checks.h"

#include "orchard_detached_catalog_checks.h"

#include "orchard_detached_coverage_checks.h"
#include "recovery_tail_effects_checks.h"
#include "orchard_detached_recovery_checks.h"
#include "orchard_detached_issuance_checks.h"
#include "orchard_issuance_retry_checks.h"
#include "orchard_detached_proof_read_checks.h"
#include "orchard_plan_recovery_checks.h"
#include "orchard_detached_finalization_checks.h"
#include "orchard_detached_shield_signing_checks.h"
#include "orchard_detached_ordinary_payment_checks.h"
#include "orchard_detached_spend_reservation_checks.h"
#include "orchard_detached_shield_reservation_checks.h"

#include "replay_header_history_checks.h"

#include "replay_coin_rollback_checks.h"
#include "replay_forest_sharing_checks.h"
#include "replay_forest_partitions_checks.h"

#include "orchard_canonical_catalog_checks.h"
#if defined(DINERO_TEST_ORCHARD_ORIGIN) || !defined(_WIN32)
#include "orchard_snapshot_runtime_checks.h"
#endif
#ifdef _WIN32
#include "orchard_history_cache_windows_checks.h"
#endif
#include "orchard_compact_service_checks.h"
#include "orchard_compact_handoff_checks.h"
#include "orchard_compact_undo_handoff_checks.h"
#include "orchard_compact_historical_undo_checks.h"
#include "orchard_compact_global_index_checks.h"
#include "orchard_compact_header_binding_checks.h"
#include "orchard_compact_header_retention_checks.h"
#include "orchard_compact_header_transition_checks.h"
#include "orchard_compact_boundary_audit_checks.h"
#include "orchard_compact_startup_audit_checks.h"

#include "orchard_pool_catalog_view_checks.h"

#include "orchard_outgoing_handoff_checks.h"

#include "orchard_compact_transition_checks.h"
#include "orchard_compact_start_checks.h"
#include "compact_header_startup_checks.h"
#include "orchard_compact_header_restore_checks.h"

#include "orchard_rpc_binding_checks.h"

#include "wallet_proof_snapshot_checks.h"

#include "wallet_proof_context_checks.h"

#include "utreexo_proof_input_capture_checks.h"

#include "orchard_compact_queued_ingress_checks.h"

#include "orchard_compact_network_checks.h"

#include "orchard_activation_status_checks.h"

#include "orchard_network_request_checks.h"

#include "orchard_compact_download_mode_checks.h"

#include "utreexo_block_payload_checks.h"

#ifdef DINERO_TEST_ORCHARD_QT_CONTRACT
#include "orchard_qt_contract_checks.h"
#endif

#ifdef DINERO_TEST_ORCHARD_HTTP_TRANSPORT
#include "orchard_http_transport_checks.h"
#endif
