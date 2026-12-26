#pragma once
#include "daemon/services/reopen_service_fence.h"
#include <chrono>
#include "daemon/iservice.h"
#include "wallet/wallet_manager.h"
#include "wallet/hd_wallet.h"
#include <memory>
#include <cstdint>
#include <string>
#include <vector>
#include <mutex>
#include <shared_mutex>
#include <condition_variable>
#include <map>
#include <thread>

namespace dinero {

// Forward declarations
class ILogger;
class BlockStorage;
namespace wallet { class OrchardProofJobs; }

/**
 * WalletService - IService wrapper for WalletManager
 *
 * Wraps existing WalletManager into IService lifecycle:
 * - Init() wires dependencies from DaemonContext (logger, config, chainstate)
 * - Start() initializes wallet directory and loads active wallet if exists
 * - Stop() ensures wallet is flushed and closed cleanly
 *
 * Dependencies: Logger, Config, Chainstate
 *
 * The WalletManager handles:
 * - Multiple named wallets (create, open, rename, delete)
 * - HD address derivation (BIP84)
 * - UTXO tracking and balance calculation
 * - Transaction history
 * - Wallet encryption/locking
 * - Address labels and address book
 */
class WalletService : public IService {
public:
    WalletService();  // Defined in .cpp to allow unique_ptr<ZKWalletSync> with forward declaration
    ~WalletService() override;  // Defined in .cpp to allow unique_ptr<ZKWalletSync> with forward declaration

    std::string Name() const override { return "WalletManager"; }

    /**
     * Initialize wallet service with dependencies from context
     * Creates WalletManager instance with datadir from config
     */
    bool Init(DaemonContext& ctx) override;

    /**
     * Start wallet service
     * - Creates wallet directory if needed
     * - Loads blockchain height from chainstate
     * - Auto-opens the last active wallet if one exists, otherwise falls back to default
     */
    bool Start() override;

    /**
     * Stop wallet service
     * - Ensures current wallet is closed cleanly
     * - Flushes any pending database writes
     */
    void Stop() override;

    // A thread-affine lifetime owner. This pins the manager through Stop, but
    // does not pin a selected wallet, database transaction, seed or chain view.
    class WalletUse final {
    public:
        ~WalletUse() noexcept;
        WalletUse(const WalletUse&)=delete;
        WalletUse& operator=(const WalletUse&)=delete;
        WalletManager& Wallet() const;
        // One bounded executor shared by this service's accounts. Retain this
        // WalletUse for every access; never keep the reference afterward.
        // This is execution ownership, not authorization for a selected wallet
        // or operation. The host still authenticates its durable reservation,
        // wallet session and exact result before Ready/admission. OFF refuses.
        wallet::OrchardProofJobs& OrchardProofs() const;
    private:
        friend class WalletService;
        WalletUse(const WalletService&,std::shared_ptr<WalletService>);
        const WalletService& service_;
        std::shared_ptr<WalletService> retained_;
        const std::thread::id thread_=std::this_thread::get_id();
        WalletManager* wallet_=nullptr;
    };
    // What Start() does when the datadir holds no wallet at all. It makes an
    // implicit "default" wallet only on a node that can credit one: the
    // implicit wallet has no screen on which to explain a refusal, so on a
    // node that never could (ChainstateService::NativeWalletServable) none is
    // made and the user creates a wallet deliberately, where they are told.
    // Nor on a node started from a snapshot: it serves one wallet, and that
    // place is for the one the user makes.
    enum class ImplicitDefaultWallet { Create, NoneOnV3Index, NoneWhileSnapshotLoads, NoneNeverCredited, NoneOnSnapshotNode };
    static constexpr ImplicitDefaultWallet DecideImplicitDefaultWallet(bool full_archive_v3,
        bool birth_precedes_snapshot, bool native_wallet_servable, bool started_from_snapshot) {
        if (full_archive_v3) return ImplicitDefaultWallet::NoneOnV3Index;
        if (birth_precedes_snapshot) return ImplicitDefaultWallet::NoneWhileSnapshotLoads;
        if (!native_wallet_servable) return ImplicitDefaultWallet::NoneNeverCredited;
        if (started_from_snapshot) return ImplicitDefaultWallet::NoneOnSnapshotNode;
        return ImplicitDefaultWallet::Create;
    }
    [[nodiscard]] static std::unique_ptr<WalletUse> AcquireWalletUse(
        std::shared_ptr<WalletService> service);
    [[nodiscard]] static std::unique_ptr<ReopenServiceFence> FenceForReopen(
        std::shared_ptr<WalletService>,std::chrono::milliseconds timeout);
    std::string ReopenWalletName(const ReopenServiceFence&) const;

    // Legacy borrowed reference: callers still serialize shutdown themselves.
    WalletManager& get() { return *wallet_mgr_; }
    const WalletManager& get() const { return *wallet_mgr_; }

    bool hasActiveWallet() const { auto use=BorrowWalletUse(); return use->Wallet().hasActiveWallet(); }
    std::string getCurrentWalletName() const { auto use=BorrowWalletUse(); return use->Wallet().getCurrentWalletName(); }
    std::vector<std::string> listWallets() const { auto use=BorrowWalletUse(); return use->Wallet().listWallets(); }

    // Ensure runtime helpers that depend on an active wallet are wired after
    // wallet.createhd / wallet.open / wallet.restore, not only at daemon start.
    bool EnsureRuntimeWalletBindings();

    // Creation temporarily unlocks an encrypted wallet and must finish initial
    // address issuance before another RPC reads secrets or v3 recovery enrolls
    // it. Both HTTP and embedded NodeCore use this same service-scoped owner.
    [[nodiscard]] std::unique_lock<std::shared_mutex> AcquireCreationOwner() const {
        return std::unique_lock<std::shared_mutex>(wallet_creation_mutex_);
    }
    [[nodiscard]] std::shared_lock<std::shared_mutex> AcquireCreationReader() const {
        return std::shared_lock<std::shared_mutex>(wallet_creation_mutex_);
    }

    // Recover the active wallet from an already-loaded AssumeUTXO snapshot.
    // Locked encrypted wallets are deliberately deferred until wallet.unlock.
    bool RecoverActiveWalletFromSnapshotIfNeeded(std::string* error = nullptr, uint64_t expected_session = 0);

    enum class CanonicalRecovery { NotRequired, AppliedPrefix, Deferred };
    // Recovery of the current wallet's already enrolled stores only. Missing
    // baselines/accounts remain deferred; no automatic enrollment or height
    // reset. Called by startup and the existing unlock recovery path.
    CanonicalRecovery RecoverActiveWalletFromCanonicalSource(std::string* error = nullptr, uint64_t expected_session = 0);

    // Deliberate v3 enrollment only. This marks the current, authenticated
    // legacy wallet Pending; source capture and owner-scoped replay follow.
    [[nodiscard]] std::string EnrollActiveLegacyTransparentWalletV3(uint64_t expected_session = 0);


private:
    std::unique_ptr<WalletUse> BorrowWalletUse() const;
    mutable std::shared_mutex wallet_creation_mutex_;
    mutable std::mutex operation_mutex_;
    mutable std::condition_variable operation_changed_;
    mutable std::map<std::thread::id,size_t> operations_by_thread_;
    mutable size_t active_operations_=0;
    bool accepting_=false;
    bool stopping_=false;
    bool reopen_fenced_=false;
    std::thread::id reopen_thread_;
    std::thread::id stopping_thread_;
    std::unique_ptr<WalletManager> wallet_mgr_;
    bool legacy_wallet_notify_started_=false;
    struct OrchardProofOwner;
    // Complete only in wallet_service.cpp; identical public class layout in
    // backend ON/OFF translation units. Destroy before the manager.
    mutable std::unique_ptr<OrchardProofOwner> orchard_proofs_;
    wallet::OrchardProofJobs& ProofsForCurrentUse() const;

    // Logger dependencies (dual pattern during migration):
    // - logger_: Legacy LoggerService (keep for compatibility during migration)
    // - logger_interface_: New ILogger dependency injection (actively used)
    std::shared_ptr<class LoggerService> logger_;
    ILogger* logger_interface_ = nullptr;

    std::shared_ptr<class ConfigService> config_;
    std::shared_ptr<class ChainstateService> chainstate_;
    BlockStorage* block_storage_ = nullptr;

    // HDWallet instance for wallet-derived helper operations
    std::unique_ptr<HDWallet> hd_wallet_;
};

} // namespace dinero
