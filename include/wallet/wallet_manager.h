#pragma once
#include <string>
#include <vector>
#include <optional>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <memory>
#include <thread>
#include <span>
#ifdef FFI_WALLET_ONLY
// iOS doesn't support std::filesystem::path - use std::string instead
#else
#include <filesystem>
#endif
#include <map>
#include <set>  // Phase 35: UTXO locking
#include <functional>  // rescanUtxoSet producer/sink
#include "interfaces/wallet_notifier.h"  // Phase 3D: Event-driven wallet updates
#include "wallet/keystore.h"  // Week 1 Day 5: WalletKeyStore interface
#include "wallet/key_identity.h"  // Week 1 Day 5: KeyID type
#include "wallet/signing_key.h"
#include "wallet/pending_payment.h"
#include "wallet/key_origin.h"  // Week 1 Day 5: KeyOriginInfo

struct sqlite3; // forward decl
struct sqlite3_mutex;

// Forward declarations
class HDWallet;
class UTXOIndex;  // Forward declaration for UTXO indexing

namespace din {
    class DescriptorStore;  // Phase 3C: Descriptor persistence
}

namespace dinero {

// Forward declarations.
// Block and Transaction are defined as `struct` in primitives/block.h and
// primitives/transaction.h. MSVC mangles class/struct differently so this
// must agree with the actual declaration.
struct Block;
struct Transaction;
struct UnsignedTransaction;
class WalletManager;
class ILogger;  // Dependency injection for logging
class UTXOIndex;  // UTXO indexing for address registration
class uint256;
class SelectedWalletHistory;
class WalletTransactionOwner;
namespace wallet { class OrchardAccountDelivery; class IWalletChainView; class IWalletMempoolView; }

namespace lightning {
    class LightningService;  // Forward declaration for Lightning integration
}

// Helper function to access WalletManager for coinbase indexing (used by BlockAcceptor)
// This avoids direct extern dependency on dinero::legacy::g_wallet_manager() unique_ptr
WalletManager* GetWalletManagerForIndexing();

struct AddressRow {
    std::string address;
    std::optional<std::string> label;
    int account = 0;
    int change  = 0;
    int index   = 0;
    bool external = false;  // true for address book entries, false for HD addresses
    std::string type = "p2tr";  // Address type: Taproot-only (BIP86)
    std::string script_pubkey;  // Bitcoin-grade: Use scriptPubKey for ownership, not address strings
};

struct CovenantDescriptorRecord {
    std::string descriptor_id;
    std::string profile;
    std::string descriptor;
    std::vector<uint8_t> script_pubkey;
    std::string label;
    std::string parent_descriptor_id;
    int64_t created_at = 0;
};

struct Bip39RecoveryMaterial {
    std::string mnemonic;
    bool passphrase_required = false;
    bool backup_acknowledged = false;
};

// Week 1 Day 5: WalletManager now implements WalletKeyStore interface
// This enables IsMine logic to query wallet keys for script ownership
class WalletManager : public WalletNotifier, public dinero::wallet::WalletKeyStore {
public:
    // A per-wallet database holds one wallet, under this id (wallet_meta,
    // the P2MR store). The open wallet's id, and every per-wallet read.
    static constexpr int kOpenWalletId = 1;

#ifdef FFI_WALLET_ONLY
    explicit WalletManager(const std::string& dataDir,
                           ILogger* logger = nullptr,
                           const std::string& walletSchemaPath = "");
#else
    explicit WalletManager(const std::filesystem::path& dataDir,
                           ILogger* logger = nullptr,
                           const std::string& walletSchemaPath = "");
#endif
    ~WalletManager() override;

    std::vector<std::string> listWallets() const;
    std::string getMostRecentlyOpenedWallet() const;
    bool exists(const std::string& name) const;
    // The name a wallet is stored under for a requested name: its registry
    // row and its file wallets/wallet_<name>.db. Keeps letters in any script;
    // empty when nothing usable is left.
    static std::string canonicalWalletName(const std::string& name);

    // BIP32 master fingerprint of the open wallet's own seed (8 lowercase hex
    // characters, the same on every device for the same recovery phrase).
    // Empty when no seed is in memory (no wallet, or locked).
    std::string masterFingerprintHex() const;
    // Records a wallet's fingerprint in the registry (public metadata).
    void rememberFingerprint(const std::string& name, uint32_t fingerprint);
    // The open wallet's fingerprint (as masterFingerprintHex), recorded in the
    // registry under the open wallet's name in the same step, so a wallet
    // switch can never file it under another wallet. Writes only when the
    // record is missing or different.
    std::string recordOpenWalletFingerprint();
    // Fingerprints the registry has, by wallet name (8 lowercase hex).
    std::map<std::string, std::string> listWalletFingerprints() const;

    // A move-only identity generated here, never reconstructed from recovery input.
    class GeneratedBip39Identity {
    public:
        GeneratedBip39Identity(GeneratedBip39Identity&&) noexcept = default;
        GeneratedBip39Identity(const GeneratedBip39Identity&) = delete;
        GeneratedBip39Identity& operator=(const GeneratedBip39Identity&) = delete;
        ~GeneratedBip39Identity();
        const std::string& Mnemonic() const { return mnemonic_; }
        const std::vector<uint8_t>& Seed() const { return seed_; }
    private:
        friend class WalletManager;
        GeneratedBip39Identity() = default;
        std::string mnemonic_;
        std::vector<uint8_t> seed_;
    };
    static GeneratedBip39Identity GenerateBip39Identity(int word_count,
                                                       const std::string& passphrase);
    // fresh_birth_height, when given, is sealed under a seed-derived key as
    // proof that this freshly generated identity has no history below it.
    void createFromGeneratedBip39(const std::string& name, GeneratedBip39Identity&& identity,
                                 const std::string& passphrase,
                                 std::optional<uint32_t> fresh_birth_height = std::nullopt);
    void create(const std::string& name);
    // Creates a new database with the supplied recovery seed as its first
    // identity. Explicit checksum bypass never stores authoritative mnemonic
    // material; existing wallets are always rejected by the creation owner.
    void createFromBip39(const std::string& name,
                         const std::string& mnemonic,
                         const std::string& bip39_passphrase,
                         bool skip_checksum = false);
    void open(const std::string& name);
    void unload();
    void rename(const std::string& oldName, const std::string& newName);
    void remove(const std::string& name); // refuses if current or has UTXOs

    std::string current() const { return current_; }
    bool hasActiveWallet() const { return !current_.empty(); }
    bool isLocked() const { std::lock_guard<std::recursive_mutex> lock(database_lifecycle_mutex_); return wallet_locked_; }
    std::string getCurrentWalletName() const { return current_; }

    // Labels and Address Book
    // is_system: true for auto-generated labels (e.g., "Coinbase block #123"), won't overwrite user labels
    void setAddressLabel(const std::string& addr, const std::string& label, bool is_system = false);
    std::optional<std::string> getAddressLabel(const std::string& addr) const;
    bool isSystemLabel(const std::string& addr) const;
    std::vector<AddressRow> listAddresses(bool includeLabels = true) const;
    void removeAddress(const std::string& addr);  // removes from address book only
    
    // HD Wallet Address Management
    void addHDAddress(const std::string& addr, int account, int change, int index, const std::string& label = "");
    int getNextAddressIndex(int account = 0, int change = 0) const;
    bool isAddressMine(const std::string& addr) const;
    bool isScriptMine(const std::string& script_pubkey) const;

    // For a new wallet made from the open one's own seed (wallet.restore,
    // from_open_wallet). The seed takes the wallet's password, if it has one;
    // nullopt if that is wrong. Neither call changes the open wallet.
    std::optional<std::vector<uint8_t>> ReadOwnSeed(const std::string& password);
    void createFromSeed(const std::string& name, const std::vector<uint8_t>& seed);
    // What the open wallet has on each script (hex) it ever had a coin on,
    // rewards that are not mature yet too; 0 if all of it is spent.
    std::map<std::string, uint64_t> AmountByScript() const;
    // Takes out the scripts that are this wallet's own: its addresses, and the
    // P2MR addresses that its recovery finds.
    void EraseOwnScripts(std::map<std::string, uint64_t>& coins);

    // Address generation (Taproot-only; non-taproot requests are ignored/rejected by callers).
    std::string getNewAddress(const std::string& label = "", const std::string& address_type = "taproot");
    std::string getNewChangeAddress(const std::string& label = "", const std::string& address_type = "taproot");
    // For an older copy of the wallet file: gives out again every Taproot
    // address up to the last one of these (script, path) that the seed proves,
    // and a few after it. Returns how many.
    size_t ReissueTaprootAddresses(const std::map<std::vector<uint8_t>, std::string>& known);
    // The index at the end of a path of this chain ("m/86'/1448'/0'/0/").
    static std::optional<uint32_t> PathIndex(const std::string& path, const std::string& chain);
    // #939 phase 2: hand out the next unissued Taproot receive script of a
    // native v3 wallet's sealed pool. Writes only the unguarded pool table
    // (issued flag and label), never the guarded script domain, so both v3
    // receipts stay valid. Needs no seed. On refusal `address` is empty and
    // error/error_code/retryable describe it.
    struct NativePoolIssue {
        std::string address, error, error_code;
        bool retryable = false;
    };
    NativePoolIssue issueNativePoolAddress(const std::string& label);
    // v8.2.4 (#939): the next pooled P2MR receive address of a native v3
    // wallet (m/88'/1448'/0'/0/idx, leaf 0). Same issuability rule as the
    // Taproot pool; writes only the unguarded pool table (and the label in
    // the separate P2MR key store), so the sealed receipts stay valid.
    NativePoolIssue issueNativeP2MRPoolAddress(const std::string& label);
    // Pool scripts listaddresses must not present as "yours to receive on":
    // unissued receive and change scripts that have no coin history.
    std::set<std::string> nativePoolHiddenAddresses() const;

    // HD Wallet integration (inject HDWallet pointer for proper address derivation)
    void setHDWallet(HDWallet* hd_wallet) { hd_wallet_ = hd_wallet; }
    HDWallet* getHDWallet() const { return hd_wallet_; }

    // UTXO Index integration (inject UTXOIndex pointer for address registration)
    void setUTXOIndex(dinero::UTXOIndex* utxo_index);
    dinero::UTXOIndex* getUTXOIndex() const { return utxo_index_; }
    // Chainstate owns the metadata-only v3 index. Once selected for this
    // process, legacy block/UTXO scanners must not write wallet rows even if
    // a caller bypasses the RPC readiness check.
    void DisableLegacyRescansForFullArchiveV3();
    bool LegacyRescansDisabledForFullArchiveV3() const;
    // A full-archive v2 source (no stateless, compact, assumeutxo, snapshot
    // or imported base) with Orchard configured. Its never-enrolled or
    // pending legacy transparent wallet is never migrated automatically; the
    // supported path is the offline `dinerod --upgrade-wallet-index-v3`.
    // Set once when chainstate binds the v2 index; one-way per manager.
    void MarkFullArchiveV2LegacySource();
    // The same v2 index on a full node that was started from an Orchard
    // snapshot. It keeps one delivery receipt too, and no index update exists
    // for it. Set once when chainstate binds that index; one-way per manager.
    void MarkSnapshotV2Source();
    // The wallet an intact v2 receipt was sealed for, as its delivery
    // identity; nothing for a v3 index or a missing or damaged receipt.
    [[nodiscard]] static std::optional<std::string> V2IndexReceiptOwner(const dinero::UTXOIndex& index);
    // Recorded by chainstate when it refuses this database session's legacy
    // (or never-enrolled) transparent recovery because the node is not a
    // full-archive source (snapshot, AssumeUTXO, compact, stateless or
    // imported pre-base). Recovery itself is unchanged. Returns true only the
    // first time for a session, so callers can log once. Cleared implicitly
    // when another database session (wallet switch or reopen) is active.
    bool NoteLegacyRecoveryRequiresFullArchive(uint64_t session);
    [[nodiscard]] bool LegacyRecoveryRequiresFullArchive(uint64_t session) const;
    // Recorded by chainstate for this database session: the node was started
    // from a snapshot that is newer than the wallet. It follows the private
    // accounts, but cannot prove which public coins the wallet has.
    void NotePublicCoinsNeedFullHistory(uint64_t session);
    [[nodiscard]] bool PublicCoinsNeedFullHistory(uint64_t session) const;
    static constexpr const char* kPublicCoinsNeedFullHistory =
        "This node was started from a snapshot and does not have the older blocks, so the public "
        "coins of this wallet may be missing here. The coins are safe. To see all of them, use the "
        "wallet in a data folder that was synced from the first block.";
    // Recorded by chainstate when a legacy wallet's full-archive v3
    // reconcile finds rows that this tip proves can never reconcile: history
    // the chain does not contain, or sends that never confirmed. Kept for this
    // database session only (a reopen re-derives it); chainstate re-checks
    // when the selected tip moves and clears it on success.
    struct LegacyReconcileRefusal {
        enum class Kind { HistoryNotOnChain, UnconfirmedSends };
        Kind kind = Kind::HistoryNotOnChain;
        uint64_t count = 0;
        uint32_t first_height = 0;  // HistoryNotOnChain only
        std::string tip_hash;       // hex of the source tip that was checked
        [[nodiscard]] std::string Message() const;
    };
    // Returns true when this session had no record or a different one, so
    // callers can log the reason once.
    bool NoteLegacyReconcileRefusal(uint64_t session, const LegacyReconcileRefusal& refusal);
    [[nodiscard]] std::optional<LegacyReconcileRefusal> LegacyReconcileRefusalFor(uint64_t session) const;
    // Also clears the wait reason below.
    void ClearLegacyReconcileRefusal(uint64_t session);
    // Why the last legacy reconcile of this session waits (retryable):
    // "node_behind" (the node does not know it is at the checked tip) or
    // "rows_above_tip". Same lifetime as the refusal record.
    void NoteLegacyReconcileWait(uint64_t session, std::string reason);
    [[nodiscard]] std::optional<std::string> LegacyReconcileWaitFor(uint64_t session) const;
// A full-archive v3 node has not yet enrolled this wallet, and enrollment
    // needs the wallet's seed: the wallet is locked. Only the user can clear it.
    // #939: a wallet with an Orchard owner that the native v3 route cannot
    // serve (DatabaseLease::NativeV3Enrollable). Say so instead of "catching up".
    // v8.2.4 (#939): set by wallet.restore on a v3 node; the runtime worker
    // continues Orchard account-0 recovery for that wallet until it completes.
    static constexpr const char* kOrchardAccount0RestorePendingSetting = "orchard_account0_restore_pending_v1";
    // The P2MR master a wallet restored from its phrase was given (sealed).
    static constexpr const char* kRecoveredPqMasterSetting = "wallet_recovered_pq_master_v1";
    // v8.2.5: swaps bind to a wallet with an Orchard owner (a delivery
    // identity with binding authority); a legacy-class wallet has none.
    static constexpr const char* kSwapLegacyWalletUnsupported =
        "Swaps need a wallet created by Dinero 8.2 or later. Create a new wallet in this app, "
        "move your funds to it, and swap from the new wallet.";
    // Last reason an automatic account-0 recovery pass did not complete
    // (empty while progressing normally); reported by wallet.getwalletinfo.
    static constexpr const char* kOrchardAccount0RestoreStatusSetting = "orchard_account0_restore_status_v1";
    static constexpr const char* kNativeWalletUnsupportedOnV3 =
        "This wallet was created or restored by Dinero 8.2 and this node's wallet index (v3) "
        "cannot track it yet. Your funds are safe on-chain: use its seed phrase in the phone app "
        "or on another node until the next update.";
    // #939 phase 1: a native wallet on v3 receives on its pre-derived pool;
    // issuing a new script after enrollment would invalidate its receipts.
    static constexpr const char* kNativeWalletAddressUnavailableOnV3 =
        "New addresses for this wallet are not available on this node yet (wallet index v3). "
        "Use one of the wallet's existing receive addresses.";
    static constexpr const char* kNativeWalletSendUnavailableOnV3 =
        "Sending from this wallet is not available on this node yet (wallet index v3). "
        "Your funds are safe; use the seed phrase in the phone app or on another node to send.";
    static constexpr const char* kNativeWalletShieldedUnavailableOnV3 =
        "Shielded (Orchard) wallet state is not available on this node yet (wallet index v3).";
    // #939 phase 2: every sealed receive script has been handed out. The
    // runtime worker is extending the pool (derive, replay, reseal).
    static constexpr const char* kNativeWalletAddressPoolExtending =
        "All of this wallet's prepared receive addresses are in use; the node is preparing more. "
        "Try again shortly, or reuse one of the wallet's existing receive addresses.";
    // ...and the extension needs the seed, so it waits for an unlock.
    static constexpr const char* kNativeWalletAddressPoolUnlockRequired =
        "All of this wallet's prepared receive addresses are in use. Unlock the wallet so this "
        "node can prepare more, or reuse one of the wallet's existing receive addresses.";
    // P2MR keys live in a separate store that a v3 enrollment cannot seal
    // atomically with the wallet's receipts; Taproot comes from the pool.
    static constexpr const char* kNativeWalletP2MRUnavailableOnV3 =
        "New post-quantum (P2MR) addresses for this wallet are not available on this node yet "
        "(wallet index v3). Request a Taproot address instead.";
    static constexpr const char* kWalletUnlockRequiredForV3Enrollment =
        "Wallet is locked: unlock it once so this node can finish setting it up. "
        "Addresses and balance appear when setup completes.";
    // The desktop app matches these two by prefix; keep them byte-identical.
    static constexpr const char* kWalletHistoryNotOnChainPrefix =
        "Wallet setup stopped: this wallet records history that is not on this chain";
    static constexpr const char* kWalletUnconfirmedSendsPrefix =
        "Wallet setup stopped: this wallet has unconfirmed transactions this node cannot finish";
        static constexpr const char* kLegacyWalletRequiresFullArchive =
        "This wallet's history predates this node's snapshot base, so it cannot be "
        "recovered on this node. Recover it on a full-archive node (full sync from "
        "genesis without a snapshot) by copying this wallet's file there, not by "
        "restoring its seed phrase; balances shown here may be stale.";
    static constexpr const char* kLegacyWalletV3UpgradeRequired =
        "Wallet index upgrade required: stop dinerod and run "
        "`dinerod --upgrade-wallet-index-v3 --datadir=<dir>`, then restart. "
        "Balances stay unavailable until the upgrade completes.";
    // The remedy was run with real folders: --adopt-wallets into a folder that
    // syncs from the first block serves every wallet copied there.
    static constexpr const char* kSecondWalletOnSnapshotNode =
        "This node cannot show this wallet: it was started from a snapshot, so it can keep one "
        "wallet up to date, and another wallet already has that place in this data folder. The coins "
        "are safe on the chain and this wallet's keys are unchanged. To use it, stop dinerod, copy the "
        "wallets into a new folder with `dinerod --adopt-wallets --from=<this folder> "
        "--datadir=<new folder>`, and start dinerod on the new folder; it reads the whole chain and "
        "can serve all wallets.";
    // A complete legacy wallet whose durable tip, scan height and in-memory
    // height are not yet one published height (delivery is still finishing).
    // Typed so balance readers can report the retryable catch-up state;
    // what() is unchanged for every other caller.
    struct HeightPublicationPending final : std::runtime_error {
        HeightPublicationPending()
            : std::runtime_error("Legacy transparent wallet height publication pending") {}
    };

    // Descriptor Store integration (inject DescriptorStore pointer for descriptor-based address generation)
    void setDescriptorStore(din::DescriptorStore* descriptor_store) { descriptor_store_ = descriptor_store; }
    din::DescriptorStore* getDescriptorStore() const { return descriptor_store_; }

    // Lightning integration (inject LightningService pointer for per-wallet Lightning)
    void setLightningService(dinero::lightning::LightningService* lightning_service) { lightning_service_ = lightning_service; }
    dinero::lightning::LightningService* getLightningService() const { return lightning_service_; }

    // Load all existing wallet addresses from watch_scripts table into UTXOIndex
    // Call this after opening a wallet to ensure all addresses are registered
    void LoadAddressesIntoUTXOIndex();

    // Add scriptPubKey to watch_scripts table for blockchain scanning
    // This is the ownership invariant: wallet must watch scripts it owns
    void addWatchScript(const std::vector<uint8_t>& script_pubkey, const std::string& path, bool is_change);

    /**
     * Persist a validated profile-v1 covenant descriptor and its watch script
     * atomically. Descriptors contain no secret key material.
     *
     * The caller must first parse and re-derive the descriptor with
     * wallet::covenant::RecoverCTVPlan/RecoverCCVPlan. This storage boundary
     * deliberately does not duplicate covenant parsing or consensus rules.
     */
    bool storeCovenantDescriptor(const CovenantDescriptorRecord& record);
    std::optional<CovenantDescriptorRecord> getCovenantDescriptor(
        const std::string& descriptor_id) const;
    std::vector<CovenantDescriptorRecord> listCovenantDescriptors() const;

    // Add address to addresses table for HD derivation tracking
    // This is the ownership invariant: wallet must track addresses it derives
    void addAddress(int account, int change, int idx, const std::string& address, const std::string& type);

    // ═══════════════════════════════════════════════════════════════════════
    // Taproot Descriptor Import (BIP341 Compliant)
    // ═══════════════════════════════════════════════════════════════════════

    /**
     * Register a Taproot address with UTXOIndex for UTXO scanning
     *
     * This registers the P2TR scriptPubKey (derived from tweaked output key)
     * with the UTXOIndex so incoming funds are detected during scanning.
     *
     * @param script_pubkey P2TR scriptPubKey: OP_1 PUSH32 <tweaked_output_key>
     * @param derivation_path Human-readable path identifier
     * @param internal_pubkey 32-byte x-only internal pubkey (before TapTweak)
     * @param output_pubkey 32-byte x-only output pubkey (after TapTweak)
     */
    void registerTaprootAddress(const std::vector<uint8_t>& script_pubkey,
                                const std::string& derivation_path,
                                const std::array<uint8_t, 32>& internal_pubkey,
                                const std::array<uint8_t, 32>& output_pubkey);

    /**
     * Register a v7 P2MR (Pay-to-Merkle-Root) scriptPubKey as wallet-owned.
     *
     * Mirrors registerTaprootAddress's two durable effects (minus the
     * Taproot-specific key mapping): live-registers with UTXOIndex so
     * incoming outputs matching this scriptPubKey are indexed as mine,
     * and persists to watch_scripts so LoadAddressesIntoUTXOIndex
     * re-registers it on subsequent wallet opens.
     *
     * Does NOT store any secret material here — PQ seeds live encrypted
     * in v7_p2mr_addresses. This function only records the ownership
     * mapping (scriptPubKey → BIP-44 derivation path).
     */
    void registerP2MRAddress(const std::vector<uint8_t>& script_pubkey,
                             const std::string& derivation_path);

    /**
     * Atomically persist an imported Taproot key, address, mapping and watched script.
     * Refuses incompatible ownership and caller-owned transactions. Publishes to
     * the live index after durable commit. This does not certify chain recovery.
     *
     * Store Taproot internal private key for signing
     *
     * Stores the internal private key (NOT tweaked) which is used for signing.
     * The wallet uses SignSchnorrWithInternalKey() which applies the tweak
     * internally during signing (handles Y parity correctly).
     *
     * @param address P2TR address (for lookup)
     * @param internal_privkey 32-byte internal private key
     * @param internal_pubkey 32-byte x-only internal pubkey
     * @param output_pubkey 32-byte x-only output pubkey (tweaked)
     * @param label Human-readable label
     */
    [[nodiscard]] bool storeTaprootKey(const std::string& address,
                         const std::array<uint8_t, 32>& internal_privkey,
                         const std::array<uint8_t, 32>& internal_pubkey,
                         const std::array<uint8_t, 32>& output_pubkey,
                         const std::string& label, uint64_t expected_session = 0,
                         bool require_empty_legacy_imports = false);

    // Pins the selected database against open/close/create and holds SQLite's
    // recursive connection mutex across a complete wallet job. Existing raw
    // SQLite callers cannot interleave statements with this lease. It does not
    // make separate wallet databases atomic or acknowledge chain delivery.
    class DatabaseLease;
    struct CheckedHdAddresses;
    // A recovery key copy is wiped on destruction. It must not be published or
    // retained beyond the owning database lease by a recovery consumer.
    class RecoverySeed {
    public:
        ~RecoverySeed() noexcept;
        RecoverySeed(const RecoverySeed&) = delete;
        RecoverySeed& operator=(const RecoverySeed&) = delete;
        [[nodiscard]] std::span<const uint8_t> Bytes() const noexcept { return bytes_; }
    private:
        friend class DatabaseLease;
        explicit RecoverySeed(WalletManager&, std::span<const uint8_t>);
        WalletManager& owner_;
        const std::thread::id thread_;
        std::array<uint8_t, 64> bytes_{};
    };
    enum class LegacyTransparentState { Absent, Pending, Complete };
    // #939: the durable class of a NATIVE wallet (Orchard owner) enrolled on a
    // full-archive v3 index. A separate column from the legacy class marker,
    // which a native wallet never writes (RequireOrchardWalletReady).
    enum class NativeV3State { Absent, Pending, Complete };
    // Pools pre-derived at native enrollment: Taproot external (receive) and
    // internal (change) 0..N-1, both sealed by the enrollment coverage.
    static constexpr int kNativeV3ReceivePool = 20;
    // #939 phase 2: with fewer unissued receive (or unused change) scripts
    // than this, the runtime worker extends that chain by kNativeV3ReceivePool.
    static constexpr int kNativeV3PoolLowWater = 5;
    class DatabaseLease {
    public:
        ~DatabaseLease() noexcept;
        DatabaseLease(const DatabaseLease&) = delete;
        DatabaseLease& operator=(const DatabaseLease&) = delete;
        [[nodiscard]] sqlite3* Database() const noexcept { return db_; }
        [[nodiscard]] const std::string& WalletName() const noexcept { return name_; }
        // Owned copy for matching pending public inputs and outputs off-lock.
        [[nodiscard]] std::set<std::string> PublicScriptHexes() const;
        // Process-local identity only, never a durable delivery checkpoint.
        [[nodiscard]] uint64_t Session() const noexcept { return session_; }
        // Process-wide count of shield history rows checked by
        // ValidateShieldHistoryInTransaction (tests).
        static uint64_t ShieldHistoryValidations() noexcept;
        // Per-manager identity, even when another instance reopens the same
        // wallet backup with the same session counter. Holds only an opaque
        // token, not WalletManager or SQLite lifetime. Service ownership is
        // still required, together with authenticated persistent identity.
        [[nodiscard]] std::shared_ptr<const void> InstanceToken() const noexcept {
            return owner_.instance_token_;
        }
        // Creates/reads a persistent database identity under this lease. Its
        // checked transaction commits before any separate-store delivery.
        // Does not certify key ownership, source history or recovery readiness.
        [[nodiscard]] std::string EnsureDeliveryIdentity();
        // A legacy transparent wallet has no Orchard account catalog. The
        // migration marker is strict: an absent column is the old schema,
        // while NULL or an unknown value in a present column is corruption.
        [[nodiscard]] auto LegacyTransparentState() const -> WalletManager::LegacyTransparentState;
        // Return the durable scan height only for a wallet with no delivery
        // identity and no Orchard catalog/owner. Read-only; a malformed old
        // schema is an error rather than proof of a safe empty balance.
        [[nodiscard]] std::optional<uint32_t> UnenrolledLegacyTransparentScanHeight() const;
        // True when the wallet carries an Orchard owner, catalog or Orchard
        // tables: the exact condition that excludes it from v3 legacy
        // enrollment (BeginLegacyTransparentMigrationV3).
        [[nodiscard]] bool HasOrchardOwnerState() const;
        // Birth height sealed at creation of a freshly GENERATED identity
        // (never a restore/import), authenticated with a key derived from the
        // unlocked seed and bound to this wallet's delivery identity. nullopt
        // when no record exists; throws when locked, mismatched or malformed.
        [[nodiscard]] std::optional<uint32_t> SealedFreshBirthHeight(uint64_t expected_session) const;
        // The ordinary-history shortcut also requires every watched or
        // spendable transparent script to derive from that same seed. A later
        // key, descriptor, watch-only or P2MR import preserves the birth
        // record but must replay history preceding wallet creation.
        [[nodiscard]] std::optional<uint32_t> SealedFreshOrdinaryBirthHeight(uint64_t expected_session) const;
        // Enroll a never-enrolled legacy wallet atomically. The identity and
        // pending marker become visible together, or neither does.
        [[nodiscard]] std::string BeginLegacyTransparentMigration();
        // Explicit full-archive v3 enrollment. Authenticates this named
        // wallet's unlocked seed and complete address/import inventory under
        // one durable transaction. An existing nonzero delivery ID is kept.
        [[nodiscard]] std::string BeginLegacyTransparentMigrationV3(
            const dinero::UTXOIndex& metadata_index, uint64_t expected_session);
        // #939 native class column. An absent column is Absent; NULL or an
        // unknown value in a present column is corruption.
        [[nodiscard]] WalletManager::NativeV3State NativeV3TransparentState() const;
        // Enrollment state of whichever typed transparent v3 delivery class
        // this wallet belongs to (legacy marker, else native column). Throws
        // if both classes are marked. Use it wherever the question is "does
        // typed v3 delivery own this wallet", not "is this a legacy wallet".
        [[nodiscard]] WalletManager::LegacyTransparentState TypedTransparentState() const;
        // Static eligibility for the native v3 route: no legacy class marker,
        // an Orchard owner, an Orchard account catalog (the route rechecks its
        // ownership inventory) and an existing nonzero delivery identity (the
        // sealed birth and catalog are bound to it). Read-only.
        [[nodiscard]] bool NativeV3Enrollable() const;
        // Explicit full-archive v3 enrollment of a NATIVE wallet (Orchard
        // owner). One durable transaction authenticates the unlocked seed and
        // inventory, pre-derives the Taproot receive pool as ordinary issued
        // rows, keeps the existing delivery ID and marks native Pending. It
        // never writes the legacy class column.
        [[nodiscard]] std::string BeginNativeTransparentMigrationV3(
            const dinero::UTXOIndex& metadata_index, uint64_t expected_session);
        // #939 phase 2. Read-only: a native-complete wallet whose pool has
        // fewer than kNativeV3PoolLowWater unissued receive or unused change
        // scripts (or no pool table yet) needs an extension.
        [[nodiscard]] bool NativeV3PoolNeedsExtension() const;
        // v8.2.4 (#939): pool indices (m/88'/1448'/0'/0/idx) that an open
        // native P2MR target still owes, ascending. A Pending wallet's
        // coverage must not run until this is empty. Read-only.
        [[nodiscard]] std::vector<int64_t> NativeP2MRTargetMissing() const;
        // The first pooled change-chain address of a native v3 wallet with no
        // coin history whose key this seed pin resolves. Enrollment receipts
        // sealed it, so paying change there derives nothing and keeps both
        // receipts valid. Empty if the pool has none. Read-only.
        [[nodiscard]] std::string NativeV3PooledChangeAddress(const RecoverySeed& owner);
        // #939 phase 2 extension, driven by the runtime worker. One durable
        // transaction (unlocked seed): requires native Complete with a sealed
        // ordinary receipt, derives the next kNativeV3ReceivePool scripts of
        // each low chain as ordinary issued rows, records them as the newest
        // pool generation and returns the wallet to native Pending, so reads
        // fail closed until a coverage replay over the grown domain reseals
        // both receipts. Pending payments are not touched. Returns false
        // (writing nothing) if no chain is low.
        [[nodiscard]] bool BeginNativePoolExtensionV3(
            const dinero::UTXOIndex& metadata_index, uint64_t expected_session);
        // A complete wallet whose folder has a new wallet index (its chain data
        // was deleted and downloaded again) returns to Pending, so the normal
        // coverage replay certifies both stores again. Its ordinary receipt
        // goes; addresses, payments and accounts stay.
        void RequireNewIndexCoverageV3(
            const dinero::UTXOIndex& metadata_index, uint64_t expected_session);
        // Financial reads/sends refuse pending migration, and refuse the
        // brief complete-before-height-publication window.
        void RequireLegacyTransparentFinancialReady() const;
        // Non-mutating: on a full-archive v2 source, this wallet is a
        // never-enrolled (absent) or pending legacy transparent wallet, or
        // another wallet owns the folder's single index delivery receipt.
        [[nodiscard]] bool LegacyV3UpgradeRequired() const;
        // Non-mutating: a full node that was started from a snapshot, whose
        // single index delivery receipt belongs to another wallet. Unlike the
        // class above there is no index update to run.
        [[nodiscard]] bool SecondWalletOnSnapshotNode() const;
        // An identity alone never makes this transparent-only wallet an
        // Orchard account or a source of Orchard binding authority.
        void RequireOrchardWalletReady() const;
        // Read an existing nonzero identity in one checked SQLite snapshot.
        // Never enroll/create an identity, change schema, or finish a caller's
        // transaction. This identifies a database; it does not authenticate keys.
        [[nodiscard]] std::array<uint8_t, 32> ReadDeliveryIdentity() const;
        // Opaque request-intent binding to this manager instance, existing
        // database identity, selected name and session. No key/SQL writes.
        // Not an RPC authorization credential or a recovery certificate.
        [[nodiscard]] std::array<uint8_t, 32> RpcBinding();
        // Checks the intended session and unlock timeout under this lease.
        // Refuses locked/missing keys; never reloads or unlocks the wallet.
        // Keep this lease until effects encrypted with the returned key commit.
        [[nodiscard]] std::unique_ptr<RecoverySeed> CopyRecoverySeed(uint64_t expected_session);
        // Resolve only under this exact lease and its already-authorized seed pin.
        [[nodiscard]] std::optional<SigningKey> ResolveSigningKey(
            const std::string& script_pubkey, const RecoverySeed& owner);
        // Exact key lookup in this lease's already-active transaction and seed
        // pin. Reads only; never begins/commits/rolls back the caller transaction.
        // `checked`: what this transaction's check of all addresses found.
        [[nodiscard]] std::optional<SigningKey> ResolveSigningKeyInTransaction(
            const std::string& script_pubkey, const RecoverySeed& owner,
            const CheckedHdAddresses* checked = nullptr);
        // Called only after exact-input signing under this lease and seed pin.
        // Commits body, real payment intent, history and reservations together;
        // no admission or chain callback is allowed while this owner is held.
        void StagePayment(const RecoverySeed&, const UnsignedTransaction&,
                          const Transaction&, const PendingPaymentIntent&);
        // Authenticate the full retained owner and exact request payload in a
        // checked transaction. No signing, coin selection, writes or submission.
        // Missing returns nullopt; malformed/unavailable/conflicting data throws.
        // Authenticate present payments using this lease/seed and an already
        // active caller transaction. Never begins, commits, rolls back or writes.
        // The caller retains the lease/seed through its own checked completion.
        [[nodiscard]] std::vector<PendingPayment> ReadPendingPaymentsInTransaction(
            const RecoverySeed&);
        // Legacy v3 recovery only, inside the caller's transaction: removes
        // the named payments from the retained owner (their inputs become
        // spendable) and keeps them in a sealed set-aside list that every
        // later request lookup still consults, so a request whose payment was
        // set aside is never issued again. Returns the removed payments.
        std::vector<PendingPayment> SetAsidePendingPaymentsInTransaction(
            const RecoverySeed&,const std::set<std::string>& txids);
        // Drops the stored payments that are finished: 100 blocks deep in the
        // chain, or never to be mined, because another transaction that deep
        // spent one of their coins, or a coin came from a mining reward or a
        // payment that the chain dropped for good. The caller knows those
        // `lost` ones (transaction IDs). The other coins of a dead payment become
        // spendable, and the history shows it as expired. A payment made for a
        // request stays: its owner looks it up. Uses its own transaction and
        // returns how many it dropped; none while the wallet's rows are not
        // checked against the chain. `dead` gets the ones that can never be mined.
        size_t ReleaseFinishedPayments(const RecoverySeed&,const std::set<std::string>& lost,
            std::vector<uint256>* dead=nullptr);
        // Names the state of the chain that the wallet's public rows were last
        // checked against. Empty while they are not checked.
        [[nodiscard]] std::string PublicRowsReceipt() const;
        // The notice a legacy v3 recovery stored when it set rows aside (JSON:
        // count, payments, file, backup, tip_height); nullopt when none.
        [[nodiscard]] std::optional<std::string> RecoverySetAsideNotice() const;
        // Read-only current-wallet coin and ordinary-reservation check under
        // the caller's transaction/seed pin. Does not establish selected-chain
        // unspentness, maturity or admission; that remains the source owner's job.
        // Bounded checked candidates only, with real supported signing keys.
        // Excludes manual locks and authenticated ordinary reservations. The
        // caller must additionally exclude Orchard reservations and validate
        // selected-chain unspentness/maturity before committing a reservation.
        [[nodiscard]] std::vector<PendingPaymentInput> ReadShieldCandidatesInTransaction(
            const RecoverySeed&);
        // Candidate DATA only. Still requires a separate current selected
        // input owner before any reservation; never adds ordinary UTXO rows.
        [[nodiscard]] std::vector<PendingPaymentInput> ReadSnapshotShieldCandidatesInTransaction(
            const RecoverySeed&,uint32_t,const uint256&,const std::string&);
        // OWNER checks only, NOT coin or history authority. Called by the
        // source-private exact-input writer AFTER current path/body checks.
        // Rejects ANY existing ordinary/frozen row rather than resurrecting or
        // rebasing it, plus manual locks, pending owners and missing real keys.
        void ValidatePostBaseShieldOwnersInTransaction(
            const RecoverySeed&,std::span<const PendingPaymentInput>);
        // Validate all present issued/imported signing tuples and PQ records
        // against the pinned live authority in this SQL snapshot. The only
        // permitted repair is completion of an authenticated, exact P2MR
        // issuance intent already committed before the separate key-store
        // write. Other missing recognition owners still refuse.
        void ValidateRecoveryInventoryInTransaction(
            const RecoverySeed&,
            std::map<std::vector<uint8_t>,std::string>* authenticated_pq_scripts=nullptr);
        // Durable cross-store P2MR issuance. The first commit records a single
        // exact derivation path; the separate key store is written next; the
        // second call authenticates that row, adopts its watch script under
        // the same wallet transaction and clears the intent. No address may
        // escape between these calls. An interrupted issuance is completed
        // only from its authenticated intent and key row.
        void BeginP2MRIssuance(const RecoverySeed&,const std::string& path,uint32_t leaf);
        void CompleteP2MRIssuance(const RecoverySeed&,const std::string& path,uint32_t leaf,
                                  const std::vector<uint8_t>& script);
        void AuthenticateP2MRInventory(const RecoverySeed&);
        // Authenticate every present predecessor import in the caller's SQL
        // snapshot and return exact script -> recorded MAIN address. The map
        // describes non-HD ownership; it contains no derivation path or secret.
        // A supplied seed pin must belong to this lease. Otherwise a local pin
        // is acquired only if an import is present. Missing/invalid keys refuse;
        // no unlock, schema write, companion row, cache or key is created.
        [[nodiscard]] std::map<std::vector<uint8_t>,std::string>
        ReadHistoricalImportScriptsInTransaction(const RecoverySeed* = nullptr);
        void ValidateUnreservedInputsInTransaction(const RecoverySeed&,
            std::span<const PendingPaymentInput>);
        [[nodiscard]] std::optional<PendingPayment> FindPaymentRequest(
            const RecoverySeed&, const PendingPaymentIntent&);
    private:
        friend class WalletManager;
        friend class WalletTransactionOwner;
        friend class wallet::OrchardAccountDelivery;
        void ValidateSnapshotShieldInputsInTransaction(const RecoverySeed&,
            std::span<const PendingPaymentInput>,uint32_t,const uint256&,const std::string&);
        // Only authenticated Orchard account Ready/current/archive owners may
        // derive this summary; no RPC accepts arbitrary history fields.
        struct ShieldHistory {
            std::string txid, address;
            uint64_t debit_una;
            int64_t created_at;
        };
        void ValidateShieldHistoryInTransaction(const RecoverySeed&,const ShieldHistory&);
        void StageShieldHistoryInTransaction(const RecoverySeed&,const ShieldHistory&,bool already_ready);
        [[nodiscard]] std::optional<PendingPayment> FindPaymentRequestInTransaction(
            const RecoverySeed&,const PendingPaymentIntent&);
        // Only the composite signing owner may append in its FULL transaction.
        // A private savepoint prevents caught errors from leaking partial writes.
        void StagePaymentInTransaction(const RecoverySeed&,const UnsignedTransaction&,
                                       const Transaction&,const PendingPaymentIntent&);
        void StagePaymentOwned(const RecoverySeed&,const UnsignedTransaction&,
                               const Transaction&,const PendingPaymentIntent&,bool caller_transaction);
        explicit DatabaseLease(WalletManager&);
        WalletManager& owner_;
        std::unique_lock<std::recursive_mutex> lock_;
        const std::thread::id thread_;
        sqlite3* db_ = nullptr;
        sqlite3_mutex* sqlite_mutex_ = nullptr;
        std::string name_;
        uint64_t session_ = 0;
    };
    // May return a lease with no selected database. Outermost entry refuses an
    // already active transaction. Nested same-thread leases share the outer
    // transaction; the last lease rolls back any transaction left open;
    // commit must be checked by the caller before publishing memory/readiness.
    [[nodiscard]] std::unique_ptr<DatabaseLease> AcquireDatabaseLease();
    // Publish already committed recovery height in memory only. SQL writes
    // would invalidate the exact ordinary-delivery receipt.
    void PublishRecoveredBlockchainHeight(uint32_t expected_previous,
                                          uint32_t recovered, uint64_t session);

    // Legacy borrowed access: this pointer alone does not pin wallet lifetime.
    sqlite3* getCurrentDatabase() const;
    
    // Wallet encryption/decryption
    void encryptWallet(const std::string& passphrase);
    void decryptWallet(const std::string& passphrase);
    void changePassphrase(const std::string& oldPassphrase, const std::string& newPassphrase);
    void lockWallet();
    // A component that keeps decrypted wallet views in memory (the Orchard
    // catalog memo) registers here; called on lock, on timeout auto-lock and
    // on every database session change (open, close, switch). Must not throw
    // and must not take wallet locks.
    static void SetDecryptedViewsClearedHook(void (*hook)() noexcept) noexcept;
    void unlockWallet(const std::string& passphrase, int timeoutSeconds = 0);
    bool isWalletEncrypted() const;
    bool isWalletLocked() const;
    using ShieldedIncomingViewingKey = std::array<uint8_t, 32>;
    std::vector<ShieldedIncomingViewingKey> GetShieldedIncomingViewingKeys() const;
    struct ShieldedRecipientViewingAuthority {
        std::array<uint8_t, 32> ivk{};
        std::array<uint8_t, 32> ak{};
        std::array<uint8_t, 32> nvk{};
    };
    std::vector<ShieldedRecipientViewingAuthority>
    GetShieldedRecipientViewingAuthorities() const;
    using ShieldedOutgoingViewingKey = std::array<uint8_t, 32>;
    std::vector<ShieldedOutgoingViewingKey> GetShieldedOutgoingViewingKeys() const;

    // ═══════════════════════════════════════════════════════════════
    // V7 post-quantum wallet integration
    // ═══════════════════════════════════════════════════════════════
    // See docs/consensus/V7_WALLET_SCHEMA.md §5b for the sourcing
    // contract. These accessors are the ONLY bridge between the v5
    // unlocked-wallet state and v7 PQ RPC handlers. No secret material
    // leaves this file in any other way.
    //
    // Both methods return nullopt when the wallet is locked.

    /** v7 BIP-32 material: (private_key, chain_code) at a given path. */
    struct V7Bip32Material {
        std::array<uint8_t, 32> private_key;
        std::array<uint8_t, 32> chain_code;
    };

    /**
     * Read the cached 32-byte v7 PQ master key. Loaded during
     * unlockWallet; scrubbed in lockWallet. Never serialized over
     * JSON-RPC — callers must use it in-process only.
     */
    std::optional<std::array<uint8_t, 32>> GetV7PqMasterKey() const;

    /**
     * For the open unencrypted wallet, when it is a restored wallet with no
     * PQ master and nothing sealed under one: issues its master, once, in its
     * own transaction. Called when P2MR keys are first needed (a restore, a
     * P2MR address request), never by open(): opening a wallet writes
     * nothing. An encrypted wallet gets it at unlock instead. A failure
     * leaves P2MR unavailable only.
     */
    void ensureRecoveredPqMaster();

    /**
     * Walk m/88'/1448'/account'/change/address_index against the
     * unlocked master_seed_ and return the 32-byte private key and
     * 32-byte chain code at that leaf.
     *
     * Intermediate BIP32Deriver state is zeroized by its destructor
     * before this method returns (per BIP32Deriver's own RAII).
     */
    std::optional<V7Bip32Material> DeriveV7Bip32Material(
        uint32_t account, uint32_t change, uint32_t address_index) const;

    /**
     * Path to the per-wallet SQLite file that v7 P2MR addresses live in.
     * Located alongside the v5 wallet DB (dataDir_/wallets/v7_p2mr_<name>
     * .sqlite). Returns empty string when no wallet is open.
     *
     * The file is created on first write by V7P2MRStore::Open; reads
     * against a fresh wallet return an empty list.
     */
    std::string GetV7P2MRStorePath() const;

    // Primary addresses — deterministic from seed, computed lazily on first access
    std::string getPrimaryAddress();
    void derivePrimaryAddresses();

    // Birthday height (chain height at wallet creation, for rescan optimization)
    bool setBirthdayHeight(int height);
    int getBirthdayHeight() const;  // Returns -1 if not set

    // Wallet encryption metadata storage (Phase: Wallet Security)
    /**
     * Store encrypted wallet metadata after wallet creation with password.
     *
     * @param wallet_name Name of the wallet being encrypted
     * @param encrypted_seed_with_tag AES-256-GCM ciphertext + 16-byte authentication tag
     * @param salt 16-byte Argon2id salt
     * @param nonce 12-byte AES-GCM nonce
     * @param argon2_iterations Argon2id iteration count (time cost)
     * @param argon2_memory_kb Argon2id memory cost in KB
     * @param argon2_parallelism Argon2id parallelism factor
     * @param master_fingerprint BIP32 master key fingerprint (first 4 bytes of HASH160(master_pubkey))
     * @return true if stored successfully
     */
    bool storeEncryptedWallet(
        const std::string& wallet_name,
        const std::vector<uint8_t>& encrypted_seed_with_tag,
        const std::vector<uint8_t>& salt,
        const std::vector<uint8_t>& nonce,
        int argon2_iterations,
        int argon2_memory_kb,
        int argon2_parallelism,
        uint32_t master_fingerprint
    );

    /**
     * Store unencrypted wallet metadata after wallet creation without password.
     *
     * @param wallet_name Name of the wallet being stored
     * @param seed Raw master seed (64 bytes)
     * @param master_fingerprint BIP32 master key fingerprint
     * @return true if stored successfully
     */
    bool storeUnencryptedWallet(
        const std::string& wallet_name,
        const std::vector<uint8_t>& seed,
        uint32_t master_fingerprint,
        bool seed_already_stored = false
    );
    
    // Balance calculation from database
    struct Balance {
        double confirmed = 0.0;          // Confirmed and spendable (includes mature coinbase)
        double unconfirmed = 0.0;        // Unconfirmed (in mempool)
        double immature = 0.0;           // Immature coinbase (not yet spendable)
        double total = 0.0;              // Total balance (confirmed + unconfirmed + immature)
        double spendable = 0.0;          // Actually spendable (confirmed only)
        int utxo_count = 0;
        int immature_utxo_count = 0;
    };
    // One checked wallet snapshot. Availability concerns recorded reservations,
    // not complete key discovery, chain readiness or authorization to spend.
    enum class ReservationStatus { Untracked, Authenticated, UnlockRequired };
    struct BalanceSummary {
        struct RecordedBalance {
            double confirmed = 0, unconfirmed = 0, immature = 0, total = 0;
            int utxo_count = 0, immature_utxo_count = 0;
        } balance;
        std::string wallet_name;
        ReservationStatus reservations = ReservationStatus::Untracked;
        std::optional<double> locked;
        std::optional<double> available_confirmed;
        std::optional<double> unavailable_confirmed_and_immature;
        uint64_t pq_confirmed_una = 0;
        std::map<std::string, double> available_by_script;
    };
    // `held`: coins ("txid:vout") that something outside of this list of payments reserves.
    BalanceSummary getBalanceSummary(const std::string& expected_wallet = {},
                                     const std::set<std::string>& held = {}) const;
    Balance getBalance(const void* mempool_ptr = nullptr) const;
    Balance getAddressBalance(const std::string& address, const void* mempool_ptr = nullptr) const;
    Balance getScriptPubKeyBalance(const std::string& script_pubkey, const void* mempool_ptr = nullptr) const;
    
    // Transaction history queries
    struct TransactionInfo {
        std::string txid;
        std::string address;
        double amount;
        int confirmations;
        std::string category; // "send", "receive", "generate"
        int64_t time;
        std::string label;
        bool is_coinbase;
        uint32_t height{0};
        // Signed but never mined, and no block can take it any more: it was
        // made before the switch to the Dinero pool, or a coin it needs is
        // gone. Its other coins are free again.
        bool expired{false};
    };
    // Transaction IDs of such payments. Their rows stay in the history. The
    // operation ID of a public payment is its transaction ID, its account -1.
    static constexpr const char* kExpiredPaymentTable=
        "CREATE TABLE IF NOT EXISTS orchard_expired_v1(operation_id BLOB PRIMARY KEY CHECK(length(operation_id)=32),"
        "account INTEGER NOT NULL,shield INTEGER NOT NULL,txid TEXT NOT NULL) WITHOUT ROWID"; // No txid: never signed.
    static std::set<std::string> ExpiredTransactions(sqlite3*, bool private_ones = true);
    // Whether an outgoing payment still waits for a block. An expired one does not.
    static bool HasUnminedOutgoing(sqlite3*, std::optional<int> wallet_id = std::nullopt);
    // `without_mined` leaves out block rewards, which can be thousands of rows.
    std::vector<TransactionInfo> getTransactionHistory(int limit = 100, int offset = 0, bool without_mined = false) const;
    std::vector<TransactionInfo> getAddressHistory(const std::string& address, int limit = 100) const;
    
    // UTXO queries for PSBT creation and spending
    struct WalletUTXO {
        std::string txid;
        uint32_t vout;
        uint64_t amount_una;
        double amount_din;
        std::string address;
        int confirmations;
        uint32_t height;        // Block height where this UTXO was created
        bool spendable;         // Considers both confirmations and coinbase maturity
        bool is_coinbase;
        bool is_mature;         // True if coinbase is mature (or not coinbase)
        std::string label;
        
        // Additional fields for spending
        std::string script_pubkey;
        bool is_spent;
        std::string derivation_path;  // BIP32 path e.g. "m/86'/1448'/0'/0/0"
        bool is_confidential = false; // True if this is a CT (confidential) output
        // Discovery DATA only. Not a current coin, maturity, spend or history receipt.
        bool snapshot_candidate = false;

        // Convenience getters for spend RPC handlers
        int64_t getAmount() const { return static_cast<int64_t>(amount_una); }
        int getVout() const { return static_cast<int>(vout); }
    };
    std::vector<WalletUTXO> listUnspentUTXOs(int min_confirmations = 1,
                                             int max_confirmations = 9999999,
                                             const wallet::IWalletMempoolView* mempool = nullptr) const;
    std::vector<WalletUTXO> getUTXOsForAddress(const std::string& address, int min_confirmations = 1) const;

    // Phase 35: UTXO Locking (wallet.lockunspent)
    // Lock/unlock UTXOs to control which coins are used for spending

    /**
     * Lock specific UTXOs (exclude from automatic coin selection)
     * @param txid Transaction ID
     * @param vout Output index
     * @return true if locked successfully
     */
    bool lockUTXO(const std::string& txid, uint32_t vout);

    /**
     * Unlock specific UTXOs (include in automatic coin selection)
     * @param txid Transaction ID
     * @param vout Output index
     * @return true if unlocked successfully
     */
    bool unlockUTXO(const std::string& txid, uint32_t vout);

    /**
     * Check if a UTXO is locked
     * @param txid Transaction ID
     * @param vout Output index
     * @return true if locked
     */
    // Requires unlock when a payment owner is installed. Authenticates the
    // complete retained set; absence means this legacy wallet has no installed
    // owner, never that historical pending transactions have been recovered.
    std::vector<PendingPayment> getPendingPayments() const;
    bool isUTXOLocked(const std::string& txid, uint32_t vout) const;

    /**
     * Get all locked UTXOs
     * @return List of locked UTXOs as "txid:vout" strings
     */
    std::vector<std::string> getLockedUTXOs() const;

    /**
     * Unlock all UTXOs
     * @return Number of UTXOs unlocked
     */
    size_t unlockAllUTXOs();

    /**
     * Get total amount of locked UTXOs in DIN
     * @return Total locked amount
     */
    double getLockedBalance() const;

    // Phase 35.4: Transaction Abandonment (wallet.abandontransaction)
    /**
     * Mark an unconfirmed transaction as abandoned
     * @param txid Transaction ID to abandon
     * @return true if successfully abandoned, false if not found or already confirmed
     */
    bool abandonTransaction(const std::string& txid);

    /**
     * Check if a transaction is abandoned
     * @param txid Transaction ID to check
     * @return true if transaction is marked as abandoned
     */
    bool isTransactionAbandoned(const std::string& txid) const;

    /**
     * Get information about an abandoned transaction (inputs returned, amount, etc.)
     * @param txid Transaction ID
     * @return JSON object with abandonment details
     */
    struct AbandonmentInfo {
        bool success;
        std::string error;
        int inputs_returned;
        double amount_returned;
    };
    AbandonmentInfo getAbandonmentInfo(const std::string& txid) const;

    // A NATIVE wallet (no legacy transparent state) is served only by runtime
    // delivery, which has just COMMITTED its tip row and its coins'
    // confirmations at `height`. Balance and coin readers count
    // confirmations from the in-memory height, and for such a wallet nothing
    // else sets it after open: a coin recovered or received since then would
    // read as unconfirmed until the node is restarted. The delivery
    // therefore publishes the height it wrote. It writes nothing itself and
    // may lower the height (a disconnect).
    //
    // A wallet with legacy transparent state is NOT touched here: its height
    // is published by PublishRecoveredBlockchainHeight, which checks the
    // durable scan watermark and the session first, and its balance readers
    // refuse until that has happened.
    void publishNativeDeliveredTipHeight(DatabaseLease& lease, uint32_t height) {
        if (lease.TypedTransparentState() != LegacyTransparentState::Absent) return;
        {
            std::lock_guard<std::mutex> lk(height_mu_);
            current_blockchain_height_ = height;
        }
        height_cv_.notify_all();
    }

    // Blockchain height access for maturity calculations
    void setBlockchainHeight(uint32_t height) {
        {
            std::lock_guard<std::mutex> lk(height_mu_);
            current_blockchain_height_ = height;
        }
        height_cv_.notify_all();
        updateUTXOMaturity();
        persistTipHeight(height);
        persistScanHeight(height);
    }

    /**
     * Block until the wallet worker has processed blocks up to at least
     * `target_height`, or until `timeout` elapses. Returns the wallet's
     * tip height at the time the wait completes.
     *
     * Use before any RPC that reads wallet UTXOs to close the race
     * between the async block-connect worker and the RPC thread.
     * Without this gate, a UTXO mined in the latest block may not yet
     * be in the wallet's utxos table when listUnspentUTXOs runs.
     */
    uint32_t WaitForHeight(uint32_t target_height,
                           std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
        std::unique_lock<std::mutex> lk(height_mu_);
        height_cv_.wait_for(lk, timeout, [&] {
            return current_blockchain_height_ >= target_height;
        });
        return current_blockchain_height_;
    }

    uint32_t getBlockchainHeight() const {
        std::lock_guard<std::mutex> lk(height_mu_);
        return current_blockchain_height_;
    }

    void persistTipHeight(uint32_t height);
    void persistScanHeight(uint32_t height);
    void loadBlockchainHeight();
    void runHealthCheck(); // Run PRAGMA quick_check at startup
    std::string runIntegrityCheck(); // Run PRAGMA integrity_check for admin RPC
    uint32_t getBlocksUntilMature(uint32_t utxo_height) const; // Calculate blocks until UTXO matures
    void validateSchemaVersion(); // Validate schema version matches compiled version
    void checkFilePermissions(); // Check database file and directory permissions
    uint32_t getCurrentBlockchainHeight() const { return current_blockchain_height_; }
    
    // Address management for transaction scanning
    std::vector<std::string> getWalletAddresses() const;

    /**
     * Get scriptPubKey for a given address (temporary bridge function for migration).
     * ⚠️ TEMPORARY: Use this only during refactor migration. Prefer direct scriptPubKey usage.
     * Queries addresses table to get script_pubkey column by address.
     *
     * @param address The bech32 address to lookup
     * @return Hex-encoded scriptPubKey or std::nullopt if not found
     */
    std::optional<std::string> getScriptPubKeyForAddress(const std::string& address) const;

    // ========================================================================
    // Phase W.2.6: Wallet Scan Status API
    // ========================================================================

    /**
     * @brief Wallet scan progress tracking
     *
     * Tracks how much of the blockchain the wallet has scanned for transactions.
     * Used by sync UX to show accurate wallet sync progress.
     */
    struct WalletScanStatus {
        uint32_t scan_height = 0;      ///< Last block height scanned by wallet
        uint32_t chain_height = 0;     ///< Current blockchain tip height
        bool is_scanning = false;      ///< True if active rescan in progress

        /**
         * @brief Calculate scan progress [0.0, 1.0]
         */
        double progress() const {
            if (chain_height == 0) return 1.0;
            return std::min(1.0, static_cast<double>(scan_height) / chain_height);
        }

        /**
         * @brief Check if wallet is fully caught up
         */
        bool is_synced() const {
            return scan_height >= chain_height && !is_scanning;
        }
    };

    /**
     * @brief Get current wallet scan status
     *
     * Thread-safe, read-only snapshot of wallet scan progress.
     *
     * @param chain_height Current blockchain tip height (optional)
     * @return Current scan status
     */
    WalletScanStatus GetScanStatus(uint32_t chain_height = 0) const;

    // ========================================================================
    // Wallet rescan functionality
    // ========================================================================
    // Legacy archival scan: owned UTXO cleanup/effects, scan progress and tip
    // commit in one checked FULL transaction; caller transactions are refused.
    // Address discovery precedes that transaction and preserves issued keys.
    // Mutable ChainDB reads do NOT certify selected history or a recovery baseline.
    // Idempotency only: local records of blocks already applied by a checked
    // snapshot recovery. This does not authorize a chain, coin or send.
    bool snapshotRecoveryAlreadyApplied(uint32_t height,const std::string& hash);
    bool rescanBlockchain(int start_height = 0,
                          int gap_limit = 20,
                          const wallet::IWalletChainView* view = nullptr);

    // Rescan against an owned, independently replayed selected history (built
    // via SelectedWalletHistory::Builder, which enforces its structure). The
    // wallet revalidates session and ownership itself; a caller gets nothing
    // beyond what rescanBlockchain grants.
    bool RescanFromSelectedHistory(int start_height, int gap_limit,
                                   const SelectedWalletHistory&, uint64_t expected_session);

    // True while exactly one database lease exists. Meaningful only while the
    // caller itself holds a lease; otherwise the answer can change under it.
    bool SoleDatabaseLeaseHeld() const;

    // True when the sealed initial PQ master is present for this seed. Needs
    // the caller's open wallet SQL transaction (throws outside one). Never
    // returns key material.
    bool InitialPqMasterPresentInTransaction(const std::vector<uint8_t>& seed);

    // A single UTXO-set coin to match against this wallet's watch_scripts.
    struct UtxoSetEntry {
        std::string txid_hex;                 // canonical txid hex (consensus convention)
        uint32_t vout = 0;
        uint64_t amount_una = 0;              // value in una
        std::vector<uint8_t> script_pubkey;   // raw scriptPubKey bytes
        uint32_t height = 0;
        bool is_coinbase = false;
    };

    // Sole producer is the selected service's checked frozen-base capture.
    // Separate DATA table; no utxos, progress, tip or account-owner updates.
    // Validates expected_session against the live lease itself.
    int DiscoverSnapshotCandidates(std::span<const UtxoSetEntry>,uint32_t base_height,
        const uint256& base,const std::string& root,uint64_t expected_session);

    // Rescan a UTXO set (e.g. an AssumeUTXO snapshot's chainstate) for coins
    // owned by this wallet, complementing the block-replay rescan which cannot
    // see pre-snapshot coins (their block bodies are absent).
    //
    // The caller supplies a complete, validated immutable source. This function
    // does not certify snapshot provenance or pre-origin history completeness.
    // `produce` calls sink once per coin and throws on any incomplete source.
    // It runs under the wallet database lease and must not acquire chain locks
    // or wait for another thread that needs the lease. Owned coins, schema and
    // scan progress commit together with synchronous=FULL. No delivery receipt
    // is created; existing mutation guards still invalidate tracked progress.
    // Returns the number of inserted/refreshed owned coins, or -1 on failure.
    // An existing caller transaction is refused without changing it.
    int rescanUtxoSet(
        const std::function<void(const std::function<void(const UtxoSetEntry&)>&)>& produce,
        uint32_t snapshot_height = 0);

    // Transaction recording for real-time updates
    // Phase 36: Added height parameter for reorg handling
    bool addTransaction(const std::string& txid, const std::string& address, double amount,
                       const std::string& category, bool is_coinbase = false,
                       const std::string& label = "", int64_t time = 0, uint32_t height = 0);
    // False with an empty error means no matching history. Optional error
    // distinguishes SQL failure for checked block delivery callers.
    bool confirmTransaction(const std::string& txid, uint32_t height, std::string* error = nullptr);

    // Phase 36: Remove transactions from orphaned blocks during reorg
    bool removeTransactionsAtHeight(uint32_t height);

    // Settings management for mining address persistence
    void setSetting(const std::string& key, const std::string& value, const std::string& wallet = "", const std::string& network = "");
    std::string getSetting(const std::string& key, const std::string& wallet = "", const std::string& network = "") const;
    bool hasSetting(const std::string& key, const std::string& wallet = "", const std::string& network = "") const;
    void setMiningAddress(const std::string& address, const std::string& wallet, const std::string& network);
    std::string getMiningAddress(const std::string& wallet = "", const std::string& network = "") const;
    
    // UTXO Management for spending (using existing UTXO struct above)

    std::vector<WalletUTXO> getAvailableUTXOs() const;

    // ========================================================================
    // Week 1 Day 5: WalletKeyStore interface implementation
    // Enables IsMine script ownership queries for descriptor wallet
    // ========================================================================

    /**
     * Check if wallet has a key by its KeyID.
     * Implements WalletKeyStore interface.
     *
     * @param key_id KeyID to check (HASH160 of pubkey)
     * @return true if key exists in wallet
     */
    bool HaveKey(const dinero::wallet::KeyID& key_id) const override;

    /**
     * Get key metadata by KeyID.
     * Implements WalletKeyStore interface.
     *
     * @param key_id KeyID to lookup
     * @return WalletKey metadata if found, nullopt otherwise
     */
    std::optional<dinero::wallet::WalletKey> GetKey(const dinero::wallet::KeyID& key_id) const override;

    /**
     * Get key metadata by output_key_id (for Taproot).
     * CRITICAL for Taproot spending: scriptPubKey contains tweaked key,
     * we need to find the internal key via output_key_id lookup.
     * Implements WalletKeyStore interface.
     *
     * @param output_key_id Tweaked output KeyID from scriptPubKey
     * @return WalletKey metadata if found, nullopt otherwise
     */
    std::optional<dinero::wallet::WalletKey> GetKeyByOutputKeyID(const dinero::wallet::KeyID& output_key_id) const override;

    /**
     * Get all keys in wallet.
     * Implements WalletKeyStore interface.
     *
     * @return Vector of all WalletKey metadata
     */
    std::vector<dinero::wallet::WalletKey> GetAllKeys() const override;

    /**
     * Add key metadata to wallet.
     * Implements WalletKeyStore interface.
     *
     * @param key WalletKey metadata to add
     * @return true if added successfully
     */
    bool AddKey(const dinero::wallet::WalletKey& key) override;

    /**
     * Check if wallet has master seed (for spending).
     * Implements WalletKeyStore interface.
     *
     * @return true if master seed available (SPENDABLE wallet)
     */
    bool HaveMasterSeed() const override;

    /**
     * Get master seed for key derivation.
     * Implements WalletKeyStore interface.
     *
     * @return Master seed bytes if available, nullopt if watch-only
     */
    std::optional<std::vector<uint8_t>> GetMasterSeed() const override;

    /**
     * Derive private key on-demand from KeyOriginInfo.
     * This is the CORE of descriptor wallets - enables spending without storing privkeys.
     * Implements WalletKeyStore interface.
     *
     * @param origin KeyOriginInfo specifying derivation path
     * @return Private key bytes if derivation succeeds, nullopt otherwise
     */
    std::optional<std::vector<uint8_t>> DerivePrivateKey(
        const dinero::wallet::KeyOriginInfo& origin) const override;

    // ========================================================================
    // Phase 3D: WalletNotifier interface implementation
    // Event-driven wallet updates from blockchain
    // ========================================================================

    /**
     * @brief Called when a block is connected to the active chain
     *
     * Automatically scans all transactions in the block and updates the wallet's
     * UTXO set for any outputs belonging to wallet addresses. This replaces
     * manual isAddressMine() checks in generatetoaddress and other locations.
     *
     * @param block The block being connected
     * @param height The height of the block in the chain
     */
    void onBlockConnected(const Block& block, uint32_t height) override;

    /**
     * @brief Called when a block is disconnected during a reorg
     * @param block The block being disconnected
     * @param height The height of the block being removed
     */
    void onBlockDisconnected(const Block& block, uint32_t height) override;

    /**
     * @brief Called when a transaction enters the mempool
     * @param tx The transaction entering the mempool
     */
    void onMempoolTransaction(const Transaction& tx) override;
    bool addUTXO(const std::string& txid, int vout, int64_t amount,
                 const std::string& address, const std::string& script_pubkey,
                 int height, bool is_coinbase);
    bool spendUTXO(const std::string& txid, int vout);
    bool removeUTXO(const std::string& txid, int vout);  // Phase 4B: Reorg support
    void updateUTXOMaturity();

    // ═══════════════════════════════════════════════════════════════
    // HD Wallet Private Key Derivation (Phase 1-3)
    // ═══════════════════════════════════════════════════════════════

    /**
     * Derive private key for a given scriptPubKey from HD wallet.
     * This is the main method used by PSBT signing to retrieve keys.
     * ⚠️ OWNERSHIP LOGIC - Uses scriptPubKey (consensus data), NOT address string.
     *
     * @param script_pubkey The hex-encoded scriptPubKey to get the private key for
     * Imported results are internal scalars. Predecessor imports used the
     * historical SHA256(x-only public key || 0x00) tweak; callers must not
     * reinterpret them as modern TapTweak signing authority.
     * @return Private key bytes (32 bytes) or std::nullopt if not found
     */
    std::optional<std::vector<uint8_t>> deriveKeyForScriptPubKey(const std::string& script_pubkey);

    // As-of lookup with explicit tweak policy and exact script binding.
    // The caller owns the returned secret; this does not pin a later job.
    std::optional<SigningKey> resolveSigningKeyForScriptPubKey(const std::string& script_pubkey);

    /**
     * Check whether the wallet has signing material for a scriptPubKey.
     * This is a metadata-only capability check and does not require the wallet
     * to be unlocked.
     */
    bool hasSigningMaterialForScriptPubKey(const std::string& script_pubkey) const;

    /**
     * Get private key for a given derivation path from HD wallet.
     * This is used by WalletTxService for transaction signing.
     *
     * @param derivation_path The BIP32 derivation path (e.g., "m/84'/1448'/0'/0/5")
     * @return Private key as hex string (64 chars), empty on failure
     */
    std::string getPrivateKeyForPath(const std::string& derivation_path);

    /**
     * Get BIP44 derivation path for a given scriptPubKey.
     * Queries address_derivation_paths table by script_pubkey column (consensus data).
     * Uses script ownership metadata rather than address strings.
     *
     * @param script_pubkey The hex-encoded scriptPubKey to lookup
     * @return Derivation path (e.g., "m/84'/1448'/0'/0/0") or std::nullopt if not found
     */
    std::optional<std::string> getDerivationPath(const std::string& script_pubkey) const;

    /**
     * Look up the derivation path for a script from the watch_scripts table.
     * Unlike getDerivationPath() which queries address_derivation_paths by hex text,
     * this queries watch_scripts by raw binary blob — required for covenant outputs
     * registered via addWatchScript() whose path is NOT in address_derivation_paths.
     *
     * @param script_pubkey Raw binary scriptPubKey bytes
     * @return Derivation path or std::nullopt if not found
     */
    std::optional<std::string> getWatchScriptPath(const std::vector<uint8_t>& script_pubkey) const;

    // =========================================================================
    // WIF (Wallet Import Format) Support
    // =========================================================================

    /**
     * Decode a WIF-encoded private key.
     * Supports both mainnet (0x9E prefix) and testnet (0xEF prefix).
     *
     * @param wif The WIF-encoded private key string
     * @return 32-byte private key, or empty vector on failure
     */
    std::vector<uint8_t> decodeWIF(const std::string& wif);

    /**
     * Encode a private key to WIF format.
     *
     * @param privkey 32-byte private key
     * @param compressed Whether to use compressed format (default: true)
     * @param testnet Whether to encode for testnet (default: false)
     * @return WIF-encoded string
     */
    std::string encodeWIF(const std::vector<uint8_t>& privkey, bool compressed = true, bool testnet = false);

    /**
     * Import a private key into the wallet.
     * Generates the corresponding address and adds it to the keystore.
     *
     * @param privkey 32-byte private key
     * @param label Optional label for the address
     * @return The generated address, or empty string on failure
     */
    // Forward imports use the current Taproot derivation. Existing legacy
    // import inventories require separate reconciliation and refuse this route.
    std::string importPrivateKey(const std::vector<uint8_t>& privkey, const std::string& label = "",
                                uint64_t expected_session = 0,
                                const std::string& expected_address = "");

    /**
     * Check if a WIF string is valid and decode info without importing.
     *
     * @param wif The WIF string to validate
     * @param is_compressed Output: whether key is compressed
     * @param is_testnet Output: whether key is for testnet
     * @return true if valid WIF format
     */
    bool validateWIF(const std::string& wif, bool& is_compressed, bool& is_testnet);

    /**
     * Store master seed in database with encryption.
     * Required for wallet.restore to persist the seed.
     * Owns a FULL transaction for the seed, required metadata and existing
     * replacement writes; refuses caller transactions. Publishes the live
     * seed only after commit. This does not certify initialization/recovery.
     * Uses PBKDF2 + AES-256-GCM encryption with user passphrase.
     *
     * @param seed The 512-bit master seed to store
     * @param passphrase User passphrase for encryption (empty = no encryption)
     * @return true if stored successfully
     */
    bool storeMasterSeed(const std::vector<uint8_t>& seed,
                         const std::string& passphrase,
                         bool reset_address_state = true);

    /**
     * Persist the entropy behind an authoritative BIP39 mnemonic.
     *
     * The entropy is AES-GCM sealed under a domain-separated key derived from
     * the active WalletManager seed. The supplied mnemonic/passphrase must
     * reproduce that exact seed before anything is written. Raw-seed legacy
     * wallets therefore cannot acquire a fabricated mnemonic.
     */
    bool storeAuthoritativeBip39Mnemonic(const std::string& mnemonic,
                                         const std::string& bip39_passphrase,
                                         std::string* error_out = nullptr);

    /**
     * Load and authenticate the mnemonic bound to the active wallet seed.
     * Encrypted wallets must be unlocked first. Returns nullopt for legacy
     * raw-seed wallets, locked wallets, or corrupt/mismatched records.
     */
    std::optional<Bip39RecoveryMaterial> loadAuthoritativeBip39Mnemonic(
        std::string* error_out = nullptr, const std::vector<uint8_t>* seed_of_locked_wallet = nullptr) const;

    bool hasAuthoritativeBip39Mnemonic() const;

    /**
     * Record that a client re-presented the exact authoritative mnemonic.
     * Passphrase-backed wallets additionally require explicit confirmation
     * that the separate BIP39 passphrase was backed up.
     */
    bool acknowledgeBip39Backup(const std::string& mnemonic,
                                bool passphrase_backed_up,
                                std::string* error_out = nullptr);

private:
    // Same recorded-reservation calculation as getBalanceSummary, but only
    // under the caller's actual lease/SQL owner and explicit captured height.
    BalanceSummary ReadBalanceSummaryInTransaction(DatabaseLease&,int64_t,
        const std::set<std::string>& additional_reservations,const RecoverySeed* existing_seed = nullptr) const;
    std::vector<PendingPayment> ReadPendingPaymentsOwned(std::span<const uint8_t> seed) const;
    std::vector<PendingPayment> ReadSetAsidePaymentsOwned(std::span<const uint8_t> seed) const;
    std::optional<std::vector<uint8_t>> deriveKeyForScriptPubKeyOwned(
        const std::string& script_pubkey, SigningKeyPolicy* policy, bool pinned_signing = false, bool owned_transaction = false,
        const CheckedHdAddresses* checked = nullptr);
    void rewriteEncryptionPolicy(const std::string& old_passphrase,
        const std::string& new_passphrase, bool encrypted);

    enum class InitialSeedKind { Generated, Recovered };
    bool storeMasterSeedOwned(const std::vector<uint8_t>& seed, const std::string& passphrase,
                              bool reset_address_state, const std::string* initial_owner,
                              std::optional<InitialSeedKind> catalog_kind = std::nullopt);
    std::optional<std::array<uint8_t, 32>> loadInitialPqMaster(const std::vector<uint8_t>& seed) const;
    // The PQ master of a wallet restored from its phrase (kept apart from the
    // initial-owner envelope, which still says "recovered"); nullopt if none.
    std::optional<std::array<uint8_t, 32>> loadRecoveredPqMaster(const std::vector<uint8_t>& seed) const;
    // The wallet's PQ master from either owner: generated (envelope) or
    // issued after a restore.
    std::optional<std::array<uint8_t, 32>> loadOwnedPqMaster(const std::vector<uint8_t>& seed) const;
    // For a restored wallet with no PQ master and nothing sealed under one:
    // issues a new master, once. Must run inside the caller's transaction.
    // Returns why it did not issue one ("" when issued or already present).
    std::string issueRecoveredPqMasterIfEligible(const std::vector<uint8_t>& seed);
    void createWithInitialSeed(const std::string& name,
                               const std::vector<uint8_t>& initial_master_seed,
                               const std::string* authoritative_mnemonic,
                               const std::string& bip39_passphrase, InitialSeedKind kind,
                               std::optional<uint32_t> fresh_birth_height = std::nullopt);

#ifdef FFI_WALLET_ONLY
    std::string dataDir_;
#else
    std::filesystem::path dataDir_;
#endif
    std::string current_;
    friend struct WalletObservationTestAccess;
    friend struct WalletDetachedReadTestAccess;
    friend struct WalletSeedReadTestAccess;
    friend struct WalletSeedWriteTestAccess;
    friend struct WalletInitialOwnerTestAccess;
    friend struct WalletOrchardCatalogTestAccess;
    friend struct WalletUnlockOwnerTestAccess;
    bool RescanBlockchainImpl(int start_height, int gap_limit,
                              const wallet::IWalletChainView*,
                              const SelectedWalletHistory*, uint64_t expected_session);
    std::vector<WalletUTXO> ReadSnapshotCandidatesOwned() const;
    friend class RuntimeOrdinaryDelivery;
    friend class RuntimeWalletRecovery;
    friend class wallet::OrchardAccountDelivery;
    int current_wallet_id_ = -1;
    // database_session_ in which ensureRecoveredPqMaster's answer became
    // final (a master, or a lasting refusal); 0 = ask again.
    uint64_t recovered_pq_master_settled_session_ = 0;

    // ═══════════════════════════════════════════════════════════════
    // Per-Wallet Database Architecture
    // ═══════════════════════════════════════════════════════════════
    sqlite3* db_ = nullptr;               // Current wallet's database (wallet_<name>.db)
    sqlite3* registry_db_ = nullptr;      // Wallet registry database (wallet_registry.db)
    mutable std::recursive_mutex database_lifecycle_mutex_;
    bool full_archive_v3_legacy_rescans_disabled_ = false; // same lock; one-way per manager
    bool full_archive_v2_legacy_source_ = false; // same lock; one-way per manager
    uint64_t public_coins_need_history_session_ = 0; // same lock
    bool snapshot_v2_source_ = false; // same lock; one-way per manager
    std::optional<uint64_t> legacy_full_archive_refused_session_; // same lock
    std::optional<std::pair<uint64_t, LegacyReconcileRefusal>> legacy_reconcile_refusal_; // same lock
    std::optional<std::pair<uint64_t, std::string>> legacy_reconcile_wait_; // same lock
    size_t database_leases_ = 0; // protected by database_lifecycle_mutex_
    size_t recovery_seeds_ = 0; // same lock; recovery seed must die before last lease
    const std::shared_ptr<const uint8_t> instance_token_ = std::make_shared<const uint8_t>(0);
    std::optional<std::array<uint8_t,32>> rpc_instance_id_; // lifecycle mutex; process-local random identity
    uint64_t database_session_ = 1; // same lock; invalidates queued jobs on replacement
    void AdvanceDatabaseSession() noexcept;
    
    // Encryption state
    bool wallet_encrypted_ = false;
    bool wallet_locked_ = true;
    std::string encryption_key_;
    int64_t unlock_timeout_ = 0;
    int64_t unlock_time_ = 0;
    
    // Blockchain state for maturity calculations.
    // Guarded by height_mu_; condition variable height_cv_ is notified by
    // setBlockchainHeight so WaitForHeight can block until the wallet
    // worker has processed a target block.
    mutable std::mutex              height_mu_;
    mutable std::condition_variable height_cv_;
    uint32_t current_blockchain_height_ = 0;

    // ═══════════════════════════════════════════════════════════════
    // Phase 35: UTXO Lock State (wallet.lockunspent)
    // ═══════════════════════════════════════════════════════════════
    // Locked UTXOs (excluded from automatic coin selection)
    // Format: "txid:vout" -> set of locked outpoints
    std::set<std::string> locked_utxos_;

    // Phase 35.4: Abandoned Transactions (wallet.abandontransaction)
    // ═══════════════════════════════════════════════════════════════
    // Abandoned transaction IDs (marked as abandoned in wallet)
    // Inputs from these transactions return to spendable set
    std::set<std::string> abandoned_transactions_;

    // ═══════════════════════════════════════════════════════════════
    // HD Wallet Internal State
    // ═══════════════════════════════════════════════════════════════

    // Logger (dependency injection) - defaults to ProductionLogger if nullptr
    ILogger* logger_ = nullptr;
    std::string wallet_schema_path_override_;

    // Pointer to HDWallet for proper BIP84 address derivation (injected from daemon)
    HDWallet* hd_wallet_ = nullptr;

    // Pointer to UTXOIndex for address registration and UTXO tracking (injected from daemon)
    dinero::UTXOIndex* utxo_index_ = nullptr;

    // Pointer to DescriptorStore for descriptor-based address generation (Phase 3C)
    din::DescriptorStore* descriptor_store_ = nullptr;

    // Pointer to LightningService for per-wallet Lightning initialization (injected from daemon)
    dinero::lightning::LightningService* lightning_service_ = nullptr;

    // Decrypted master seed (512 bits / 64 bytes) - kept in memory when wallet unlocked
    std::vector<uint8_t> master_seed_;

    // Shielded incoming viewing keys are receive/view-only. They are derived
    // after a successful passphrase unlock and intentionally survive both the
    // spend-unlock timeout and wallet.lock so incoming shielded notes can still
    // be detected while spending stays locked.
    std::vector<ShieldedIncomingViewingKey> shielded_incoming_viewing_keys_;
    std::vector<ShieldedRecipientViewingAuthority>
        shielded_recipient_viewing_authorities_;
    // Outgoing viewing keys reveal sent-note metadata but do not authorize a
    // spend. Like ivks, they intentionally survive wallet.lock after one
    // successful unlock so background confirmation/reorg scanning continues.
    std::vector<ShieldedOutgoingViewingKey> shielded_outgoing_viewing_keys_;

    // ═══════════════════════════════════════════════════════════════
    // V7 post-quantum wallet master key (spec V7_WALLET_SCHEMA.md §5b)
    // ═══════════════════════════════════════════════════════════════
    // 32-byte AEAD key used to seal per-address pq_seed blobs in the
    // v7_p2mr_addresses table. Loaded in unlockWallet, OPENSSL_cleansed
    // in lockWallet. Persisted encrypted under encryption_key_ in the
    // "v7_pq_master_key_encrypted" wallet-settings row.
    std::array<uint8_t, 32> pq_master_key_{};
    bool                     pq_master_key_loaded_ = false;

    // Primary addresses — deterministic from seed, cached on open/unlock
    std::string primary_address_;          // Transparent (Taproot, index 0)

    // Private key cache for performance (address -> private_key)
    // Keys are encrypted in memory using encryption_key_
    std::map<std::string, std::vector<uint8_t>> private_key_cache_;

    // ═══════════════════════════════════════════════════════════════
    // HD Wallet Helper Methods
    // ═══════════════════════════════════════════════════════════════

    /**
     * Load and decrypt master seed from database.
     * Seed is kept in memory (master_seed_) while wallet is unlocked.
     *
     * @param passphrase User passphrase for decryption
     * @return Decrypted master seed or std::nullopt if wrong passphrase or not found
     */
    std::optional<std::vector<uint8_t>> loadMasterSeed(const std::string& passphrase);

    std::string resolveWalletSchemaPath() const;

    /**
     * Cache a derived private key in memory for performance.
     * Key is encrypted using wallet encryption_key_.
     *
     * @param address The address this key belongs to
     * @param key The 32-byte private key to cache
     */
    void cachePrivateKey(const std::string& address, const std::vector<uint8_t>& key);

    /**
     * Clear the private key cache (called when wallet is locked).
     */
    void clearPrivateKeyCache();

    void initializeDatabase();
    void ensureWalletIdentityRow();
    void initializeRegistry();
    void close();
    void closeRegistry();
    static std::string sanitize(const std::string& name);
    void removeRowsLeftByOldNameRule();
    int getWalletId(const std::string& name) const;

    // ═══════════════════════════════════════════════════════════════
    // Wallet Registry Helper Methods
    // ═══════════════════════════════════════════════════════════════
    /**
     * Register a new wallet in the registry database.
     *
     * @param name Wallet name
     * @param path Path to wallet database file
     * @param network Network (mainnet/testnet/regtest)
     * @param encrypted Whether wallet is encrypted
     * @param fingerprint BIP32 master fingerprint (4 bytes)
     * @return true if registered successfully
     */
    bool registerWalletInRegistry(
        const std::string& name,
        const std::string& path,
        const std::string& network,
        bool encrypted,
        const std::vector<uint8_t>& fingerprint
    );

    /**
     * Get wallet path from registry.
     *
     * @param name Wallet name
     * @return Path to wallet database file or empty string if not found
     */
    std::string getWalletPathFromRegistry(const std::string& name) const;

    /** Repair stale absolute path in registry (iOS container UUID change). */
    void updateWalletPathInRegistry(const std::string& name, const std::string& newPath);

    /**
     * Update last_opened timestamp for a wallet in registry.
     *
     * @param name Wallet name
     */
    void updateLastOpened(const std::string& name);
    
    // Transaction analysis for blockchain scanning
    bool analyzeTransaction(const char* raw_hex, const std::vector<std::string>& wallet_addresses, 
                          TransactionInfo& tx, uint32_t height) const;
    double calculateMiningReward(uint32_t height) const;
    void setCurrentWallet(const std::string& name, int wallet_id);
    
    // Address validation
    bool isValidDineroBech32(const std::string& addr) const;

    // Address extraction from scriptPubKey
    std::string extractAddressFromScript(const std::vector<uint8_t>& scriptPubKey) const;

    // Encryption helpers
    std::string deriveKey(const std::string& passphrase, const std::string& salt) const;
    std::string deriveKeyLegacy(const std::string& passphrase, const std::string& salt) const;
    std::string encryptData(const std::string& data, const std::string& key) const;
    std::string decryptData(const std::string& encryptedData, const std::string& key) const;
    void checkUnlockTimeout();

    // SQLite helpers/migration
    static void exec(sqlite3* db, const char* sql);
    static int  getUserVersion(sqlite3* db);
    static void setUserVersion(sqlite3* db, int v);
    static bool tableExists(sqlite3* db, const char* name);
    static bool columnExists(sqlite3* db, const char* table, const char* col);
    void assertNoRetiredLegacyCoinTypeInWalletDatabase(const std::string& wallet_name) const;
    void migrate(sqlite3* db);
};

} // namespace dinero
