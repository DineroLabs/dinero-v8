#include "daemon/services/wallet_service.h"
#include "storage/chain_db_wallet_view.h"
#include "daemon/services/logger_service.h"
#include "daemon/services/config_service.h"
#include "daemon/services/chainstate_service.h"
#include "daemon/services/wallet_catchup.h"
#include <optional>
#include <utility>
#include "daemon/daemon_context.h"
#include "daemon/config.h"
#include "daemon/rpc/wallet_gui_handlers.h"  // For RpcCreateHDWallet
#include "common/ilogger.h"           // For ILogger interface dependency injection
#include "wallet/wallet_worker.h"
#include "wallet/hd_wallet.h"         // Phase F.5: For BIP32 view key derivation
#include "consensus/coin_type.h"      // DINERO_COIN_TYPE
#include "consensus/chainparams.h"
#include "primitives/block.h"          // For dinero::Block
#include <filesystem>
#include <stdexcept>
#ifdef DINERO_HAS_ORCHARD_PROOF_HOST
#include "wallet/orchard_proof_jobs.h"
#endif

namespace dinero {

namespace {
constexpr const char* kV3OwnerScopedRecoveryPending =
    "v3 owner-scoped recovery pending; legacy wallet index and block replay are unavailable";
}

// The worker owns its randomized plans and results; it calls no wallet,
// chainstate or service callback while proving. Its destructor drains before
// wallet_mgr_ destruction even when ordinary scope exit omits explicit Stop.
struct WalletService::OrchardProofOwner {
#ifdef DINERO_HAS_ORCHARD_PROOF_HOST
    wallet::OrchardProofJobs jobs;
    OrchardProofOwner(){jobs.Start();}
    void Shutdown(){jobs.Shutdown();}
#else
    void Shutdown(){}
#endif
};
wallet::OrchardProofJobs& WalletService::WalletUse::OrchardProofs() const {
    (void)Wallet(); // Enforce the existing thread-affine lifetime owner.
    return service_.ProofsForCurrentUse();
}

wallet::OrchardProofJobs& WalletService::ProofsForCurrentUse() const {
#ifdef DINERO_HAS_ORCHARD_PROOF_HOST
    std::lock_guard<std::mutex> lock(operation_mutex_);
    if(!wallet_mgr_||!operations_by_thread_.contains(std::this_thread::get_id()))
        throw std::runtime_error("Wallet proof execution requires an active service owner");
    if(!orchard_proofs_){
        if((!accepting_&&!reopen_fenced_)||stopping_)throw std::runtime_error("Wallet proof execution unavailable during shutdown");
        auto owned=std::make_unique<OrchardProofOwner>();
        orchard_proofs_=std::move(owned);
    }
    return orchard_proofs_->jobs;
#else
    throw std::runtime_error("Orchard wallet backend unavailable");
#endif
}

// Constructor and destructor must be defined in .cpp to allow unique_ptr<ZKWalletSync> with forward declaration
WalletService::WalletService() = default;
WalletService::~WalletService() = default;

std::unique_ptr<ReopenServiceFence> WalletService::FenceForReopen(
    std::shared_ptr<WalletService> service,std::chrono::milliseconds timeout) {
    if(!service||timeout<std::chrono::milliseconds::zero()||timeout>std::chrono::seconds(30))
        throw std::invalid_argument("Invalid wallet reopen fence");
    std::unique_lock lock(service->operation_mutex_);
    if(service->operations_by_thread_.contains(std::this_thread::get_id())||service->stopping_||
        service->reopen_fenced_||!service->accepting_||!service->wallet_mgr_)
        throw std::runtime_error("Wallet reopen fence unavailable");
    service->accepting_=false;service->reopen_fenced_=true;service->reopen_thread_=std::this_thread::get_id();
    const auto resume=[service](bool open){
        std::lock_guard guard(service->operation_mutex_);
        if(!service->reopen_fenced_||service->reopen_thread_!=std::this_thread::get_id())std::terminate();
        service->reopen_fenced_=false;service->reopen_thread_={};
        if(open&&service->wallet_mgr_&&!service->stopping_)service->accepting_=true;
        service->operation_changed_.notify_all();
    };
    std::unique_ptr<ReopenServiceFence> fence;
    try {fence.reset(new ReopenServiceFence(service.get(),resume));}
    catch(...){service->accepting_=true;service->reopen_fenced_=false;service->reopen_thread_={};throw;}
    bool drained=false;
    try{drained=service->operation_changed_.wait_for(lock,timeout,[&]{return service->active_operations_==0;});}
    catch(...){lock.unlock();fence.reset();throw;}
    if(!drained){
        lock.unlock();fence.reset();throw std::runtime_error("Wallet reopen fence timed out");
    }
    return fence;
}
std::string WalletService::ReopenWalletName(const ReopenServiceFence& fence) const {
    fence.RequireOwner(this);return wallet_mgr_->getCurrentWalletName();
}

bool WalletService::Init(DaemonContext& ctx) {
    // Init/Start remain serialized startup operations. Never replace a manager
    // that already belongs to this service or one being drained.
    { std::lock_guard<std::mutex> lock(operation_mutex_);
      if (wallet_mgr_ || accepting_ || stopping_) return false; }
    // Wire dependencies from context
    logger_ = std::dynamic_pointer_cast<LoggerService>(ctx.logger);
    // Use dedicated wallet logger if available, fallback to shared logger
    logger_interface_ = ctx.wallet_logger ? ctx.wallet_logger : ctx.logger_interface;
    config_ = std::dynamic_pointer_cast<ConfigService>(ctx.config);
    chainstate_ = std::dynamic_pointer_cast<ChainstateService>(ctx.chainstate);
    block_storage_ = ctx.block_storage.get();

    if (!logger_interface_) {
        throw std::runtime_error("[WalletService] Logger interface dependency missing");
    }
    if (!config_) {
        logger_interface_->error("[WalletService] Config dependency missing");
        return false;
    }

    // Note: Chainstate is optional during Init - may not be ready yet
    // WalletWorker will be initialized in Start() when chainstate is available

    // Get data directory from config
    std::string datadir = config_->DataDir();
    std::string wallet_schema_path = config_->GetString("wallet-schema-path", "");

    logger_interface_->info("[WalletService] Initializing with data directory: " + datadir);
    if (!wallet_schema_path.empty()) {
        logger_interface_->info("[WalletService] Using wallet schema override path: " + wallet_schema_path);
    }

    try {
        // Create WalletManager with data directory (it handles /wallets subdirectory internally)
        #ifdef FFI_WALLET_ONLY
        auto manager = std::make_unique<WalletManager>(datadir, logger_interface_, wallet_schema_path);
        #else
        auto manager = std::make_unique<WalletManager>(std::filesystem::path(datadir), logger_interface_, wallet_schema_path);
        #endif

        // Week 5: Bridge pattern removed - all code now uses ctx.daemon->wallet->get()
        logger_interface_->info("[WalletService] WalletManager created successfully");
        { std::lock_guard<std::mutex> lock(operation_mutex_);
          wallet_mgr_=std::move(manager);accepting_=true; }
        return true;

    } catch (const std::exception& e) {
        logger_interface_->error("[WalletService] Failed to create WalletManager: " + std::string(e.what()));
        return false;
    }
}

bool WalletService::Start() {
    std::unique_ptr<WalletUse> use;
    try { use=BorrowWalletUse(); } catch (const std::exception&) {
        return false;
    }
    std::unique_ptr<ChainstateService::WalletIndexUse> index_use;
    try { if (chainstate_) index_use=ChainstateService::AcquireWalletIndexUse(chainstate_); }
    catch (const std::exception&) { return false; }
    if (!wallet_mgr_) {
        logger_interface_->error("[WalletService] Cannot start - wallet manager not initialized");
        return false;
    }

    logger_interface_->info("[WalletService] Starting wallet service...");

    try {
        // No wallet database is bound yet. WalletManager::open() performs the
        // health check after binding and initializing that wallet's database.

        // Get the real blockchain height first. The wallet scan watermark must
        // not be read until the active wallet has been opened below: before
        // open(), WalletManager has no per-wallet database bound and reports
        // the default height 0, which used to enqueue a genesis-to-tip replay
        // on every daemon restart.
        uint32_t actual_blockchain_height = 0;
        uint32_t wallet_scan_height = 0;
        bool needs_catchup_scan = false;
        bool legacy_scan_suppressed = false;
        if (chainstate_) {
            actual_blockchain_height = chainstate_->getBlockHeight();
            logger_interface_->info("[WalletService] Real blockchain height from chainstate: "
                + std::to_string(actual_blockchain_height));
        }

        // Initialize wallet worker thread for block notifications
        // Get UTXO index from chainstate service if available
        UTXOIndex* utxo_index = nullptr;
        if (chainstate_) {
            utxo_index = &index_use->Index();
            logger_interface_->info("[WalletService] UTXO index acquired from chainstate");
        } else {
            logger_interface_->warning("[WalletService] Chainstate not available - wallet worker will start without UTXO index");
        }

        const bool full_archive_v3 = utxo_index && utxo_index->IsFullArchiveV3MetadataOnly();
        if (full_archive_v3) {
            // The v3 index authenticates archive metadata only. Runtime
            // delivery owns wallet coins; the legacy worker and manager
            // address registration would write an unrelated v2 view.
            if (WalletNotify::IsInitialized() || wallet_mgr_->getUTXOIndex())
                throw std::runtime_error("v3 wallet source has an active legacy writer");
            wallet_mgr_->DisableLegacyRescansForFullArchiveV3();
            legacy_scan_suppressed = true;
            logger_interface_->info("[WalletService] Full-archive v3 wallet source: legacy writers disabled");
        }

        // ✅ CRITICAL FIX: Pass WalletManager to enable UTXO database persistence
        if (!full_archive_v3) {
            WalletNotify::Initialize(utxo_index, wallet_mgr_.get());
            legacy_wallet_notify_started_ = true;
            logger_interface_->info("[WalletService] Wallet worker thread started with database persistence");
        }

        // The legacy v2 wallet registers addresses in its UTXO index.
        // Full-archive v3 keeps the metadata-only index owned by chainstate.
        if (full_archive_v3) {
            logger_interface_->info("[WalletService] v3 metadata-only index retained by chainstate");
        } else if (utxo_index) {
            wallet_mgr_->setUTXOIndex(utxo_index);
            if (chainstate_ && chainstate_->FullArchiveV2LegacySourceClass(*utxo_index)) {
                wallet_mgr_->MarkFullArchiveV2LegacySource();
                logger_interface_->info("[WalletService] Full-archive v2 source: incomplete legacy wallets require the offline v3 upgrade");
            } else if (chainstate_ && chainstate_->FullNodeStartedFromOrchardSnapshot()) {
                wallet_mgr_->MarkSnapshotV2Source();
            }
            logger_interface_->info("[WalletService] ✅ UTXOIndex set in WalletManager");
        } else {
            logger_interface_->error("[WalletService] ❌ CRITICAL: UTXOIndex not available!");
            logger_interface_->error("[WalletService] Wallet UTXO tracking will NOT work.");
            logger_interface_->error("[WalletService] Ensure Chainstate is initialized before WalletService.");
        }

        // ⚡ Inject LightningService pointer into WalletManager
        // This enables per-wallet Lightning initialization
        if (chainstate_) {
            auto daemon_ctx = DaemonContext::instance();
            if (daemon_ctx && daemon_ctx->lightning) {
                wallet_mgr_->setLightningService(daemon_ctx->lightning.get());
                logger_interface_->info("[WalletService] ⚡ LightningService injected into WalletManager");
            } else {
                logger_interface_->warning("[WalletService] Lightning service not available in daemon context");
            }
        }

        // Check for existing wallets
        auto wallets = wallet_mgr_->listWallets();
        std::string never_credited;
        const auto implicit_wallet = !wallets.empty() ? ImplicitDefaultWallet::Create
            : DecideImplicitDefaultWallet(full_archive_v3,
                  chainstate_ && chainstate_->WalletBirthPrecedesSnapshot(actual_blockchain_height),
                  !chainstate_ || full_archive_v3 || chainstate_->NativeWalletServable(&never_credited),
                  chainstate_ && chainstate_->FullNodeStartedFromOrchardSnapshot());
        if (wallets.empty() && implicit_wallet == ImplicitDefaultWallet::NoneOnV3Index) {
            // #939: no implicit default wallet on a v3 node; the user creates
            // one explicitly (wallet.createhd), which the native route enrolls.
            logger_interface_->info("[WalletService] No wallets found; on a wallet index v3 node "
                                    "create one with wallet.createhd");
        } else if (wallets.empty() && implicit_wallet == ImplicitDefaultWallet::NoneWhileSnapshotLoads) {
            // A first run from a snapshot: the height here is a placeholder
            // below the snapshot base, and a wallet sealed with it would never
            // recover its coins. Create no implicit wallet; the user creates one
            // with wallet.createhd once the node is at its snapshot base.
            logger_interface_->info("[WalletService] No wallets found; the node is still loading its starting "
                                    "snapshot. Create a wallet with wallet.createhd once it has loaded");
        } else if (wallets.empty() && implicit_wallet == ImplicitDefaultWallet::NoneOnSnapshotNode) {
            // The first wallet takes this node's only delivery receipt, so an
            // implicit one would lock out the wallet the user makes next.
            logger_interface_->info("[WalletService] No wallets found; this node was started from a snapshot and "
                                    "serves one wallet. Create it with wallet.createhd");
        } else if (wallets.empty() && implicit_wallet == ImplicitDefaultWallet::NoneNeverCredited) {
            logger_interface_->warning("[WalletService] No wallets found and no default wallet was created. " +
                                       never_credited);
        } else if (wallets.empty()) {
            logger_interface_->info("[WalletService] No wallets found - creating default HD wallet");
            try {
                // User-facing wallets must begin from BIP39 recovery material.
                // RpcCreateHDWallet creates the DB, replaces its internal
                // bootstrap seed before any address can be exposed, binds the
                // mnemonic entropy to that active seed, and returns the phrase
                // for client presentation. Calling create() first used to make
                // the RPC fail with "Wallet already exists", leaving a raw-seed
                // wallet with no recoverable mnemonic.
                din::Json createhd_params;
                createhd_params[0] = "default";  // wallet name
                createhd_params[1] = 12;         // word count
                createhd_params[2] = "";         // bip39 passphrase (empty)
                createhd_params[3] = "";         // encryption password (empty for regtest/auto-creation)

                auto createhd_result = dinero::rpc::RpcCreateHDWallet(
                    createhd_params, wallet_mgr_.get(), actual_blockchain_height);
                if (createhd_result.isMember("error")) {
                    throw std::runtime_error("Failed to generate HD seed: " + createhd_result["error"].asString());
                }
                if (!createhd_result.isMember("mnemonic") ||
                    createhd_result["mnemonic"].asString().empty() ||
                    !wallet_mgr_->hasAuthoritativeBip39Mnemonic()) {
                    throw std::runtime_error(
                        "HD wallet creation did not persist authoritative BIP39 recovery material");
                }

                // Do not log the phrase. It remains retrievable from the active
                // wallet via wallet.exportseed until the user records it.
                createhd_result["mnemonic"] = "";
                logger_interface_->info("[WalletService] ✅ Auto-created and opened 'default' BIP39 HD wallet");
                logger_interface_->warning(
                    "[WalletService] RECOVERY BACKUP REQUIRED: retrieve the authoritative phrase with "
                    "wallet.exportseed, store it offline, then call wallet.acknowledgeseedbackup");

                // Load any existing addresses into UTXOIndex (now populated with first address from HD wallet)
                if (!full_archive_v3) wallet_mgr_->LoadAddressesIntoUTXOIndex();

            } catch (const std::exception& e) {
                logger_interface_->error("[WalletService] Failed to auto-create default wallet: " + std::string(e.what()));
                logger_interface_->info("[WalletService] User can manually create wallet via RPC");
            }
        } else {
            logger_interface_->info("[WalletService] Found " + std::to_string(wallets.size()) + " wallet(s):");
            for (const auto& name : wallets) {
                logger_interface_->info("[WalletService]   - " + name);
            }

            std::string wallet_to_open = wallet_mgr_->getMostRecentlyOpenedWallet();
            if (wallet_to_open.empty() &&
                std::find(wallets.begin(), wallets.end(), "default") != wallets.end()) {
                wallet_to_open = "default";
            }

            if (!wallet_to_open.empty()) {
                try {
                    wallet_mgr_->open(wallet_to_open);
                    logger_interface_->info("[WalletService] Auto-opened wallet: " + wallet_to_open);

                } catch (const std::exception& e) {
                    logger_interface_->warning("[WalletService] Could not auto-open wallet '" +
                                               wallet_to_open + "': " + std::string(e.what()));
                }
            }
        }

        if (wallet_mgr_->hasActiveWallet()) {
            EnsureRuntimeWalletBindings();
            std::string canonical_error;
            // The boundary's first independent genesis replay belongs to the
            // running RuntimeDeliveryWorker, never the listener startup path.
            // Defer without claiming recovery or allowing a legacy catch-up scan.
            const bool activation_parent=chainstate_ &&
                uint64_t(actual_blockchain_height)+1==Params().orchard_activation_height;
            const auto canonical=activation_parent ? CanonicalRecovery::Deferred :
                RecoverActiveWalletFromCanonicalSource(&canonical_error);
            if(activation_parent)canonical_error="Activation-parent wallet recovery queued for the runtime worker";
            legacy_scan_suppressed=full_archive_v3 || canonical!=CanonicalRecovery::NotRequired;
            if(!legacy_scan_suppressed&&GetConfig().utreexo_stateless&&
               chainstate_&&chainstate_->GetSnapshotWalletRecoveryBaseHeight()>0){
                // Bootstrap height is not a reorg or wallet recovery source.
                // Preserve the durable wallet and index; the explicit checked
                // phone path must reconcile them after selected state is ready.
                legacy_scan_suppressed=true;
                logger_interface_->info("[WalletService] Phone snapshot wallet preserved; explicit authenticated recovery required");
            }
            if (canonical==CanonicalRecovery::Deferred) {
                logger_interface_->warning("[WalletService] " + canonical_error);
            } else if (canonical==CanonicalRecovery::AppliedPrefix) {
                logger_interface_->info("[WalletService] Current wallet recovered through a captured canonical prefix");
            }

            // The active wallet database is bound now, so this reads the
            // durable per-wallet watermark rather than WalletManager's
            // pre-open default. Only genuinely missing heights are replayed.
            if (!legacy_scan_suppressed) try {
                wallet_mgr_->loadBlockchainHeight();
                wallet_scan_height = wallet_mgr_->getCurrentBlockchainHeight();
                logger_interface_->info("[WalletService] Wallet scan progress: "
                    + std::to_string(wallet_scan_height));

                if (chainstate_ && wallet_scan_height < actual_blockchain_height) {
                    logger_interface_->warning("[WalletService] Wallet is behind blockchain ("
                        + std::to_string(wallet_scan_height) + " < "
                        + std::to_string(actual_blockchain_height)
                        + ") - will trigger catch-up scan");
                    needs_catchup_scan = true;
                } else if (chainstate_ && wallet_scan_height > actual_blockchain_height) {
                    logger_interface_->warning("[WalletService] Wallet is AHEAD of blockchain ("
                        + std::to_string(wallet_scan_height) + " > "
                        + std::to_string(actual_blockchain_height)
                        + ") - chain was likely wiped/reorged. Rewinding wallet.");
                    wallet_mgr_->setBlockchainHeight(actual_blockchain_height);
                    wallet_scan_height = 0;
                    needs_catchup_scan = true;
                } else if (!chainstate_) {
                    logger_interface_->warning("[WalletService] Chainstate not available - using wallet height: "
                        + std::to_string(wallet_scan_height));
                }
            } catch (const std::exception& e) {
                logger_interface_->warning("[WalletService] Could not load wallet scan height: "
                    + std::string(e.what()));
                logger_interface_->warning(
                    "[WalletService] UTXO maturity calculations may be inaccurate until chainstate syncs");
            }

            if (!wallet_mgr_->hasAuthoritativeBip39Mnemonic()) {
                logger_interface_->warning(
                    "[WalletService] ACTIVE WALLET HAS NO AUTHORITATIVE MNEMONIC: this wallet predates "
                    "mnemonic-backed creation or uses a raw seed. Preserve a verified encrypted wallet "
                    "backup and migrate funds to a mnemonic-backed wallet before relying on seed recovery.");
            } else if (wallet_mgr_->getSetting("bip39_backup_acknowledged") != "1") {
                logger_interface_->warning(
                    "[WalletService] RECOVERY BACKUP NOT ACKNOWLEDGED: retrieve wallet.exportseed, "
                    "store it offline, then call wallet.acknowledgeseedbackup");
            }
        }

        // Snapshot UTXO-set rescan for a wallet that becomes active AFTER an
        // AssumeUTXO snapshot was already loaded (e.g. fast-sync the node, THEN
        // open/import/restore the wallet). In that order the LoadSnapshot hook
        // ran wallet-absent, so the pre-base coins were never recorded — and the
        // block-replay catch-up below cannot recover them because the node is
        // headers-only with no block bodies under the snapshot base height.
        //
        // Gate: while an AssumeUTXO snapshot is active OR after its history has
        // been promoted. Promotion proves history but does not materialize the
        // missing pre-base block bodies, so late wallet recovery still requires
        // the snapshot UTXO section. Never run on a normal full node. The rescan
        // upsert is idempotent, so a redundant run is harmless.
        //
        // The rescan operates on the ACTIVE wallet only, so on a multi-wallet node
        // sweep EVERY wallet: open each, rescan from the snapshot, then restore the
        // originally-active wallet. This surfaces every wallet's pre-snapshot coins
        // at once instead of only the auto-opened one.
        const uint32_t snapshot_recovery_base = chainstate_ && !legacy_scan_suppressed
            ? chainstate_->GetSnapshotWalletRecoveryBaseHeight() : 0u;
        if (chainstate_ && snapshot_recovery_base > 0 && !wallets.empty()) {
            // Capture the wallet to restore as active afterward (open() below
            // overwrites the "most recently opened" marker).
            const std::string preferred_wallet = wallet_mgr_->hasActiveWallet()
                ? wallet_mgr_->getCurrentWalletName() : std::string();
            for (const auto& wname : wallets) {
                try {
                    wallet_mgr_->open(wname);
                    std::string recovery_error;
                    if (!RecoverActiveWalletFromSnapshotIfNeeded(&recovery_error)) {
                        logger_interface_->warning(
                            "[WalletService] Snapshot recovery deferred for wallet '" +
                            wname + "': " + recovery_error);
                    }
                } catch (const std::exception& e) {
                    logger_interface_->warning("[WalletService] Snapshot rescan failed for wallet '"
                        + wname + "': " + std::string(e.what()));
                }
            }
            // Restore the originally-active wallet and re-establish its bindings.
            if (!preferred_wallet.empty()) {
                try {
                    wallet_mgr_->open(preferred_wallet);
                    EnsureRuntimeWalletBindings();
                } catch (const std::exception&) {}
            }
            // Re-read the restored wallet's durable watermark. A locked wallet
            // may have been deliberately deferred, so never claim it reached
            // the chain tip merely because the multi-wallet sweep completed.
            if (wallet_mgr_->hasActiveWallet()) {
                std::string canonical_error;
                const auto canonical=RecoverActiveWalletFromCanonicalSource(&canonical_error);
                legacy_scan_suppressed=full_archive_v3 || canonical!=CanonicalRecovery::NotRequired;
            if(!legacy_scan_suppressed&&GetConfig().utreexo_stateless&&
               chainstate_&&chainstate_->GetSnapshotWalletRecoveryBaseHeight()>0){
                // Bootstrap height is not a reorg or wallet recovery source.
                // Preserve the durable wallet and index; the explicit checked
                // phone path must reconcile them after selected state is ready.
                legacy_scan_suppressed=true;
                logger_interface_->info("[WalletService] Phone snapshot wallet preserved; explicit authenticated recovery required");
            }
                if (legacy_scan_suppressed) {
                    needs_catchup_scan=false;
                    if (canonical==CanonicalRecovery::Deferred)
                        logger_interface_->warning("[WalletService] " + canonical_error);
                } else {
                    wallet_mgr_->loadBlockchainHeight();
                    wallet_scan_height = wallet_mgr_->getCurrentBlockchainHeight();
                    needs_catchup_scan = wallet_scan_height < actual_blockchain_height;
                }
            }
        }

        // Trigger catch-up scan if wallet is behind blockchain
        // This happens AFTER wallet is opened so rescan has an active wallet
        // We manually trigger WalletNotify for each missed block
        if (!legacy_scan_suppressed && needs_catchup_scan && wallet_mgr_->hasActiveWallet() && chainstate_ &&
            wallet_mgr_->isLocked()) {
            logger_interface_->warning(
                "[WalletService] Wallet catch-up deferred: encrypted wallet is locked; "
                "unlock it once to resume recovery");
        } else if (!legacy_scan_suppressed && needs_catchup_scan && wallet_mgr_->hasActiveWallet() && chainstate_) {
            logger_interface_->info("[WalletService] Triggering catch-up scan from height " 
                + std::to_string(wallet_scan_height + 1) + " to " + std::to_string(actual_blockchain_height) + "...");
            
            try {
                // Phase 39: Get ChainDB via ChainstateService (ChainManager deleted)
                auto chainstate = std::dynamic_pointer_cast<dinero::ChainstateService>(chainstate_);
                auto* chain_db = chainstate ? chainstate->GetChainDB() : nullptr;
                if (!chain_db || !chainstate) {
                    logger_interface_->error("[WalletService] ChainDB not available for catch-up scan");
                } else {

                    // The legacy wallet worker consumes historical Block
                    // bodies only. This loop refuses the first unavailable
                    // height; typed Orchard recovery has its own source path.
                    wallet_catchup::RequireContiguous(wallet_scan_height,
                        actual_blockchain_height, [&](uint32_t height)
                            -> std::optional<std::pair<uint256, Block>> {
                        const auto hash_result = chain_db->getBlockHashByHeight(height);
                        if (!hash_result.ok() || hash_result.value().IsNull())
                            return std::nullopt;
                        const uint256& block_hash = hash_result.value();
                        auto block_result = chainstate->getBlockByHash(block_hash);
                        if (!block_result.ok()) return std::nullopt;
                        return std::make_pair(block_hash, std::move(block_result.value()));
                    }, [&](uint32_t height, const uint256& block_hash, const Block& block) {
                        if ((height - wallet_scan_height) % 1000 == 0)
                            logger_interface_->info("[WalletService] Catch-up progress: " +
                                std::to_string(height) + "/" + std::to_string(actual_blockchain_height));
                        // Phase M.0: Convert uint256 to string at wallet boundary.
                        WalletNotify::OnBlockConnected(height, block_hash.GetHex(), block.vtx);
                        logger_interface_->info("[WalletService]   Queued block " + std::to_string(height)
                            + " (" + std::to_string(block.vtx.size()) + " txs)");
                    });

                    logger_interface_->info("[WalletService] Wallet catch-up blocks queued for scanning");

                    // Priority 3 FIX: Validate wallet UTXOs against consensus
                    // This removes any phantom UTXOs that may have been created by incomplete reorgs
                    if (utxo_index && chain_db) {
                        try {
                            size_t phantoms = utxo_index->ValidateAgainstConsensus(
                                [chain_db](const TxId& txid, uint32_t vout) -> bool {
                                    auto result = chain_db->getCoin(txid.AsUint256(), vout);
                                    return result.ok();
                                });
                            if (phantoms > 0) {
                                logger_interface_->warning("[WalletService] Priority 3 FIX: Removed "
                                    + std::to_string(phantoms) + " phantom UTXOs");
                            } else {
                                logger_interface_->info("[WalletService] ✅ Wallet UTXO validation passed (no phantoms)");
                            }
                        } catch (const std::exception& val_err) {
                            logger_interface_->warning("[WalletService] UTXO validation failed: "
                                + std::string(val_err.what()));
                        }
                    }
                }
            } catch (const std::exception& rescan_err) {
                logger_interface_->error("[WalletService] Wallet catch-up scan failed: " + std::string(rescan_err.what()));
            }
        }

        logger_interface_->info("[WalletService] Wallet service started successfully");

        return true;

    } catch (const std::exception& e) {
        logger_interface_->error("[WalletService] Failed to start: " + std::string(e.what()));
        return false;
    }
}

bool WalletService::EnsureRuntimeWalletBindings() {
    std::unique_ptr<WalletUse> use;
    try { use=BorrowWalletUse(); } catch (const std::exception&) { return false; }
    if (!wallet_mgr_ || !wallet_mgr_->hasActiveWallet()) {
        return false;
    }

    std::unique_ptr<ChainstateService::WalletIndexUse> index_use;
    try {
        if (chainstate_) {
            index_use=ChainstateService::AcquireWalletIndexUse(chainstate_);
            if (index_use->Index().IsFullArchiveV3MetadataOnly()) {
                if (wallet_mgr_->getUTXOIndex() || WalletNotify::IsInitialized()) return false;
            } else if (wallet_mgr_->getUTXOIndex()!=&index_use->Index()) return false;
        }
    } catch (const std::exception&) { return false; }

    try {
        if (!index_use || !index_use->Index().IsFullArchiveV3MetadataOnly())
            wallet_mgr_->LoadAddressesIntoUTXOIndex();
    } catch (const std::exception& e) {
        logger_interface_->error("[WalletService] Script inventory reload refused: " + std::string(e.what()));
        return false;
    }

    try {
        if (!wallet_mgr_->getHDWallet()) {
            auto cfg = std::dynamic_pointer_cast<ConfigService>(config_);
            std::string hd_dir = (cfg ? cfg->getDataDir() : ".") + "/hd_wallet";
            hd_wallet_ = HDWallet::Open(hd_dir, dinero::consensus::DINERO_COIN_TYPE, false);
            if (hd_wallet_) {
                wallet_mgr_->setHDWallet(hd_wallet_.get());
                logger_interface_->info("[WalletService] ✅ HDWallet wired into WalletManager");
            }
        }
    } catch (const std::exception& e) {
        logger_interface_->warning("[WalletService] Runtime wallet binding incomplete: " + std::string(e.what()));
    }

    // Wallet selection/reload does not issue an operator address or relabel
    // an attached vault. That immutable routing owner is authenticated by the
    // explicit vault.create/open operations, independent of wallet binding.

    return wallet_mgr_->hasActiveWallet();
}

WalletService::CanonicalRecovery WalletService::RecoverActiveWalletFromCanonicalSource(std::string* error, uint64_t expected_session) {
    if (error) error->clear();
    try {
        auto use=BorrowWalletUse();
        if (!chainstate_ || !use->Wallet().hasActiveWallet())
            throw std::runtime_error("wallet or chainstate unavailable");
        auto index=ChainstateService::AcquireWalletIndexUse(chainstate_);
        const auto recovered=index->Index().IsFullArchiveV3MetadataOnly() ?
            chainstate_->resumeRuntimeWalletRecoveryV3IfNeeded(use->Wallet(),index->Index(),expected_session) :
            chainstate_->resumeRuntimeWalletRecoveryIfNeeded(use->Wallet(),index->Index(),expected_session);
        if (!recovered.ok() && use->Wallet().AcquireDatabaseLease()->LegacyV3UpgradeRequired())
            throw std::runtime_error(WalletManager::kLegacyWalletV3UpgradeRequired);
        if (!recovered.ok() && use->Wallet().AcquireDatabaseLease()->SecondWalletOnSnapshotNode())
            throw std::runtime_error(WalletManager::kSecondWalletOnSnapshotNode);
        if (!recovered.ok())
            throw std::runtime_error("canonical wallet recovery deferred: checked source, unlocked keys and authenticated store baselines are required");
        return *recovered ? CanonicalRecovery::AppliedPrefix : CanonicalRecovery::NotRequired;
    } catch (const std::exception& e) {
        if (error) *error=e.what();
        return CanonicalRecovery::Deferred;
    }
}

std::string WalletService::EnrollActiveLegacyTransparentWalletV3(uint64_t expected_session) {
    auto recovery_owner=AcquireCreationReader();
    auto use = BorrowWalletUse();
    if (!chainstate_ || !use->Wallet().hasActiveWallet())
        throw std::runtime_error("V3 legacy wallet or chainstate unavailable");
    auto index = ChainstateService::AcquireWalletIndexUse(chainstate_);
    if (!index->Index().IsFullArchiveV3MetadataOnly() || use->Wallet().getUTXOIndex() != nullptr)
        throw std::runtime_error("V3 legacy wallet enrollment requires detached metadata-only index");
    auto lease = use->Wallet().AcquireDatabaseLease();
    const auto session = lease->Session();
    if (expected_session && expected_session != session)
        throw std::runtime_error("V3 legacy wallet enrollment session changed");
    return lease->BeginLegacyTransparentMigrationV3(index->Index(), session);
}

bool WalletService::RecoverActiveWalletFromSnapshotIfNeeded(std::string* error, uint64_t expected_session) {
    if (error) error->clear();
    std::unique_ptr<WalletUse> use;
    try { use=BorrowWalletUse(); } catch (const std::exception&) {
        if (error) *error="wallet service unavailable";
        return false;
    }
    if (!wallet_mgr_ || !wallet_mgr_->hasActiveWallet() || !chainstate_) {
        if (error) *error = "wallet or chainstate is unavailable";
        return false;
    }

    std::unique_ptr<ChainstateService::WalletIndexUse> index_use;
    try {
        index_use=ChainstateService::AcquireWalletIndexUse(chainstate_);
        if (index_use->Index().IsFullArchiveV3MetadataOnly()) {
            if (error) *error=kV3OwnerScopedRecoveryPending;
            return false;
        }
        if (wallet_mgr_->getUTXOIndex()!=&index_use->Index()) {
            if (error) *error="wallet index binding does not match current source";
            return false;
        }
    } catch (const std::exception& e) { if (error) *error=e.what();return false; }

    const auto canonical=RecoverActiveWalletFromCanonicalSource(error,expected_session);
    if (canonical==CanonicalRecovery::AppliedPrefix) return true;
    if (canonical==CanonicalRecovery::Deferred) {
        // Keep recovery deferred. Discovery of real frozen-base candidates is
        // useful to a restored phone, but is NOT permission to fall through to
        // the old scan/watermark writer or mark an incomplete history complete.
        if (!wallet_mgr_->isLocked()) {
            uint64_t session=expected_session;
            if(!session){auto lease=wallet_mgr_->AcquireDatabaseLease();session=lease->Session();}
            const auto discovered=chainstate_->DiscoverSnapshotWalletCandidates(*wallet_mgr_,session);
            if(discovered.ok()&&error)*error="Snapshot funding candidates discovered: "+std::to_string(*discovered)+
                "; canonical history/index recovery remains deferred";
        }
        return false;
    }

    try {
        const uint32_t base_height = chainstate_->GetSnapshotWalletRecoveryBaseHeight();
        if (base_height == 0) {
            return true;  // Normal full-chain node; no snapshot recovery is needed.
        }

        if(GetConfig().utreexo_stateless){
            if(error)*error="phone wallet requires explicit authenticated snapshot recovery";
            return false;
        }

        // The legacy tail scanner reads the durable archival tip, not the
        // selected snapshot tip. Check it BEFORE trusting an old completion
        // marker or importing base coins (which could revive post-base spends).
        // A snapshot-aware selected-source reconciliation must handle this
        // mismatch; it is never a completed empty tail scan.
        const auto selected = chainstate_->GetSyncSnapshot();
        auto* database = chainstate_->GetChainDB();
        const auto durable = database ? database->getTip() : StatusOr<TipInfo>(Status::Invalid);
        if (!durable.ok() || durable->height < 0 ||
            uint32_t(durable->height) != selected.active_tip_height ||
            durable->hash != selected.active_tip_hash) {
            if (error) *error = "snapshot wallet recovery requires a selected historical source; existing inventory preserved";
            return false;
        }

        static constexpr const char* kRecoveryMarker =
            "assumeutxo_wallet_recovery_base";
        const std::string expected_marker = std::to_string(base_height);
        if (wallet_mgr_->getSetting(kRecoveryMarker) == expected_marker) {
            return true;
        }

        // Shielded block replay requires viewing keys. Opening an encrypted
        // wallet intentionally leaves those keys unavailable, so doing rescan
        // setup here would guarantee a later failure. wallet.unlock calls this
        // method again after the keys have been loaded.
        if (wallet_mgr_->isLocked()) {
            if (error) {
                *error = "encrypted wallet is locked; unlock it once to finish recovery";
            }
            return false;
        }

        const int recorded =
            chainstate_->RescanWalletFromSnapshotUTXOs(*wallet_mgr_, base_height);
        if (recorded < 0) {
            if (error) *error = "snapshot UTXO source unavailable";
            return false;
        }
        if (recorded > 0) {
            logger_interface_->info(
                "[WalletService] Snapshot UTXO-set rescan recorded " +
                std::to_string(recorded) + " owned coin(s) for wallet '" +
                wallet_mgr_->getCurrentWalletName() + "' at base height " +
                std::to_string(base_height));
        }

        const uint32_t tip_height = chainstate_->getBlockHeight();
        if (base_height < tip_height) {
            auto* chain_db = chainstate_->GetChainDB();
            std::optional<dinero::storage::ChainDbWalletView> chain_view;
            if (chain_db) chain_view.emplace(*chain_db, block_storage_, chainstate_->typedWalletBlockReader());
            if (!chain_view || !wallet_mgr_->rescanBlockchain(
                    static_cast<int>(base_height + 1),
                    /*gap_limit=*/20,
                    &*chain_view)) {
                if (error) *error = "post-snapshot wallet replay failed";
                return false;
            }
        }

        // Mark completion only after both the UTXO snapshot import and every
        // post-base block succeed. This prevents repeated startup rewrites.
        wallet_mgr_->setSetting(kRecoveryMarker, expected_marker);
        return true;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
}

void WalletService::Stop() {
    {
        std::unique_lock<std::mutex> lock(operation_mutex_);
        if (operations_by_thread_.count(std::this_thread::get_id()))
            throw std::logic_error("Cannot stop wallet service inside an active operation");
        if(reopen_fenced_&&reopen_thread_==std::this_thread::get_id())
            throw std::logic_error("Commit or abandon the wallet reopen fence before Stop");
        operation_changed_.wait(lock,[&]{return !reopen_fenced_;});
        while (stopping_) {
            if (stopping_thread_==std::this_thread::get_id())
                throw std::logic_error("Recursive wallet shutdown is not available");
            operation_changed_.wait(lock,[&]{return !stopping_;});
        }
        // A prior shutdown attempt may have retained the manager after a
        // required prerequisite failed. Recheck it and finish the retry.
        if (!wallet_mgr_) return;
        accepting_=false;stopping_=true;stopping_thread_=std::this_thread::get_id();
        operation_changed_.notify_all();
        operation_changed_.wait(lock,[&]{return active_operations_==0;});
    }
    // No chain/database lock is acquired while waiting above. Existing daemon
    // shutdown order stops incoming work before this service; old raw-reference
    // callers do not gain a lifetime guarantee from this operation owner.
    try { if (logger_interface_) logger_interface_->info("[WalletService] Stopping wallet service..."); }
    catch (...) { /* Diagnostics cannot prevent drain and close. */ }
    try {
        // Existing operation owners have drained. Join without the lifecycle,
        // wallet SQLite or selected-chain mutex; active proof computation is
        // nonpreemptible, so this is not a bounded shutdown-time guarantee.
        if(orchard_proofs_)orchard_proofs_->Shutdown();
        if (legacy_wallet_notify_started_) {
            WalletNotify::Shutdown();
            legacy_wallet_notify_started_=false;
        }
        wallet_mgr_->setHDWallet(nullptr);
    } catch (...) {
        // Keep the actual manager/helper owned if prerequisite shutdown did
        // not finish. New operations stay refused; a later Stop may retry.
        std::lock_guard<std::mutex> lock(operation_mutex_);
        stopping_=false;stopping_thread_={};operation_changed_.notify_all();
        throw;
    }
    std::unique_ptr<WalletManager> retired;
    std::unique_ptr<OrchardProofOwner> retired_proofs;
    std::unique_ptr<HDWallet> retired_hd;
    {
        std::lock_guard<std::mutex> lock(operation_mutex_);
        retired_proofs=std::move(orchard_proofs_);
        retired=std::move(wallet_mgr_);retired_hd=std::move(hd_wallet_);
    }
    // The manager is destroyed before the separately owned HD helper.
    retired_proofs.reset();retired.reset();retired_hd.reset();
    {
        std::lock_guard<std::mutex> lock(operation_mutex_);
        stopping_=false;stopping_thread_={};operation_changed_.notify_all();
    }
    try { if (logger_interface_) logger_interface_->info("[WalletService] Wallet service stopped cleanly"); }
    catch (...) {}
}

} // namespace dinero
